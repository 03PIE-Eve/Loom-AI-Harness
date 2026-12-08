#include "reminder_calendar.hpp"
#include <QDateTime>
#include <QRegularExpression>
#include <algorithm>

using namespace loom_ai::ports;
namespace {
constexpr qint64 dayMs = 86400000;
constexpr qint64 lastInstant = 253402300799999LL;
[[noreturn]] void invalid(const char* reason)
{
    throw plugin_runtime::makeError(plugin_runtime::ErrorCode::InvalidArgument, reason);
}
bool includes(const uint8_t* field, int n) { return (field[n / 8] & (1u << (n % 8))) != 0; }

// Narrow the upstream grammar before passing it to the numeric field parser.
// Normalize wide integers here because the upstream lexer accumulates into int.
QString numericField(const QString& field)
{
    static const QRegularExpression syntax(QStringLiteral(R"(\A(?:(\*)|([0-9]+)(?:-([0-9]+))?)(?:/([0-9]+))?\z)"));
    QStringList elements;
    for (const auto& element : field.split(',')) {
        const auto m = syntax.match(element);
        if (!m.hasMatch()) invalid("Invalid Cron field; use numbers, lists, ranges or range steps");
        const auto number = [&](int capture) {
            bool ok = false;
            const auto value = m.captured(capture).toULongLong(&ok);
            if (!ok || value > 9007199254740991ULL) invalid("Invalid Cron integer");
            // Every supported field has width at most 60. Larger bounds
            // remain invalid and larger steps still select only the first bit.
            return static_cast<int>(std::min<qulonglong>(value, 100));
        };
        const bool wildcard = !m.captured(1).isEmpty();
        const bool range = !m.captured(3).isEmpty();
        int start = wildcard ? 0 : number(2);
        int end = range ? number(3) : start;
        QString part = wildcard ? QStringLiteral("*") : QString::number(start);
        if (range && end != start) part += '-' + QString::number(end);
        if (!m.captured(4).isEmpty()) {
            auto step = number(4);
            if (!step || (!wildcard && !range)) invalid("Cron steps require a wildcard or range and a positive integer");
            if (wildcard || end != start) part += '/' + QString::number(step);
        }
        elements.append(part);
    }
    return elements.join(',');
}

// An offset can change within a civil day. Enumerate the surrounding zone
// transitions, including both endpoints for fixed-offset and Windows backends.
QVector<int> offsetsAround(qint64 center, const QTimeZone& zone)
{
    const auto from = QDateTime::fromMSecsSinceEpoch(center - 2 * dayMs, Qt::UTC);
    const auto to = QDateTime::fromMSecsSinceEpoch(center + 2 * dayMs, Qt::UTC);
    QVector<int> offsets{zone.offsetFromUtc(from), zone.offsetFromUtc(to)};
    for (const auto& t : zone.transitions(from, to)) offsets.append(t.offsetFromUtc);
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    return offsets;
}
qint64 firstCopy(qint64 wallMs, const QVector<int>& offsets, const QTimeZone& zone)
{
    // A larger offset maps a repeated minute to its earlier UTC copy.
    for (auto it = offsets.crbegin(); it != offsets.crend(); ++it) {
        auto instant = wallMs - *it * 1000LL;
        if (instant <= 0 || instant > lastInstant) continue;
        if (zone.offsetFromUtc(QDateTime::fromMSecsSinceEpoch(instant, Qt::UTC)) == *it) return instant;
    }
    return 0;
}
}

ReminderCalendar::ReminderCalendar(ReminderCalendarRule rule)
    : rule_(std::move(rule)), zone_(rule_.timeZone.toUtf8())
{
    const auto& r = rule_;
    static const auto zones = QTimeZone::availableTimeZoneIds();
    if (!zone_.isValid() || r.timeZone.size() > 128 || (r.timeZone != "UTC" &&
        (!zones.contains(r.timeZone.toUtf8()) || r.timeZone.startsWith("UTC+") || r.timeZone.startsWith("UTC-"))))
        invalid("Unknown IANA time zone in this Qt installation");
    QString expression;
    if (r.kind == ReminderCalendarKind::Cron) {
        if (r.hour || r.minute || r.weekdays || r.expression.size() > 255 || r.expression != r.expression.trimmed())
            invalid("Invalid Cron rule");
        expression = r.expression.simplified();
    } else {
        if (!r.expression.isEmpty() || r.hour < 0 || r.hour > 23 || r.minute < 0 || r.minute > 59)
            invalid("Invalid reminder time");
        QString days = QStringLiteral("*");
        if (r.kind == ReminderCalendarKind::Weekly) {
            if (!r.weekdays || r.weekdays > 127) invalid("Select one or more weekdays");
            QStringList selected;
            for (int i = 0; i < 7; ++i) if (r.weekdays & (1u << i)) selected.append(QString::number((i + 1) % 7));
            days = selected.join(',');
        } else if (r.kind != ReminderCalendarKind::Daily || r.weekdays) invalid("Invalid calendar reminder kind");
        expression = QStringLiteral("%1 %2 * * %3").arg(r.minute).arg(r.hour).arg(days);
    }
    auto fields = expression.split(' ');
    if (fields.size() != 5) invalid("Cron requires five numeric fields");
    eitherDay_ = !fields[2].startsWith('*') && !fields[4].startsWith('*');
    for (auto& field : fields) field = numericField(field);
    const char* error = nullptr;
    cron_parse_expr(fields.join(' ').toLatin1().constData(), &fields_, &error);
    if (error) invalid("Cron field outside its allowed range");
    for (int h = 0; h < 24; ++h) if (includes(fields_.hours, h))
        for (int m = 0; m < 60; ++m) if (includes(fields_.minutes, m)) minutes_.append(h * 60 + m);
    // Every possible Gregorian month/day exists in a leap year.
    if (!eitherDay_) {
        for (int m = 1; m <= 12; ++m) if (includes(fields_.months, m))
            for (int d = 1; d <= QDate(2000, m, 1).daysInMonth(); ++d)
                if (includes(fields_.days_of_month, d)) return;
        invalid("Calendar rule selects no valid date");
    }
}

qint64 ReminderCalendar::occurrence(qint64 utcMs, bool forward) const
{
    if (forward && utcMs >= lastInstant) return 0;
    const auto initialOffsets = offsetsAround(utcMs, zone_);
    const auto anchor = QDateTime::fromMSecsSinceEpoch(utcMs + 1000LL *
        (forward ? initialOffsets.front() : initialOffsets.back()), Qt::UTC);
    auto date = anchor.date();
    const auto limit = date.addYears(forward ? 400 : -400);
    // Cover local civil dates adjoining the supported UTC endpoints.
    while (date.isValid() && (forward ? date <= limit : date >= limit) &&
        date >= QDate(1969, 12, 31) && date <= QDate(10000, 1, 1)) {
        if (!includes(fields_.months, date.month() - 1)) {
            const QDate monthStart(date.year(), date.month(), 1);
            date = forward ? monthStart.addMonths(1) : monthStart.addDays(-1);
            continue;
        }
        const bool dom = includes(fields_.days_of_month, date.day());
        const bool dow = includes(fields_.days_of_week, date.dayOfWeek() % 7);
        if (eitherDay_ ? dom || dow : dom && dow) {
            const auto midnight = QDateTime(date, QTime(0, 0), Qt::UTC).toMSecsSinceEpoch();
            const auto offsets = offsetsAround(midnight, zone_);
            const auto bound = date == anchor.date() ? anchor.time().msecsSinceStartOfDay() / 60000 : (forward ? 0 : 1439);
            const auto it = forward ? std::lower_bound(minutes_.begin(), minutes_.end(), bound) :
                                      std::upper_bound(minutes_.begin(), minutes_.end(), bound);
            auto index = static_cast<int>(it - minutes_.begin()) - (forward ? 0 : 1);
            for (; index >= 0 && index < minutes_.size(); index += forward ? 1 : -1) {
                auto instant = firstCopy(midnight + minutes_.at(index) * 60000LL, offsets, zone_);
                if (instant && (forward ? instant > utcMs : instant <= utcMs)) return instant;
            }
        }
        date = date.addDays(forward ? 1 : -1);
    }
    return 0;
}
