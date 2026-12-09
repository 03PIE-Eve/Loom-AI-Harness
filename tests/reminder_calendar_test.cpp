#include "reminders.hpp"
#include "recurring_workflows.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <stdexcept>

using namespace loom_ai::ports;
namespace pr = plugin_runtime;
namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
const QString scope(64, 'c');
qint64 utc(const char* value)
{
    auto date = QDateTime::fromString(QString::fromLatin1(value) + 'Z', Qt::ISODate);
    CHECK(date.isValid());
    return date.toMSecsSinceEpoch();
}
ReminderDefinition definition(const QString& id = "r") { return {scope, id, "chat-1", "title", "body", 0, 0}; }
ReminderCalendarRule daily(int h, int m, QString zone = "UTC")
{
    return {ReminderCalendarKind::Daily, std::move(zone), h, m, 0, {}};
}
ReminderCalendarRule cron(QString expr, QString zone = "UTC")
{
    return {ReminderCalendarKind::Cron, std::move(zone), 0, 0, 0, std::move(expr)};
}
void expectNext(const ReminderCalendarRule& rule, const char* now, const char* expected)
{
    QTemporaryDir dir;
    Reminders store(dir.path(), [&] { return utc(now); });
    auto created = store.createCalendar(definition(), rule);
    CHECK(created.hasValue());
    auto result = store.list(scope);
    CHECK(result.hasValue() && result.value().size() == 1);
    auto actual = result.value().at(0).nextAtUtcMs;
    if (actual != utc(expected)) qWarning() << rule.timeZone << rule.expression << now << expected <<
        QDateTime::fromMSecsSinceEpoch(actual, Qt::UTC);
    CHECK(actual == utc(expected));
}
void calendarRules()
{
    expectNext(daily(9, 0, "Asia/Shanghai"), "2026-05-03T00:59:59", "2026-05-03T01:00:00");
    expectNext({ReminderCalendarKind::Weekly, "UTC", 10, 15, 17, {}}, "2026-05-04T10:15:00", "2026-05-08T10:15:00");
    expectNext(cron("0 9 31 * *"), "2026-03-31T09:00:00", "2026-05-31T09:00:00");
    expectNext(cron("0 9 29 2 *"), "2096-02-29T09:00:00", "2104-02-29T09:00:00");
    // May 1, 2026 is Friday. Restricted DOM or DOW selects the next Monday.
    expectNext(cron("0 9 1 * 1"), "2026-05-01T09:00:00", "2026-05-04T09:00:00");
    expectNext(cron("0 9 */2 * 1"), "2026-05-01T09:00:00", "2026-05-11T09:00:00");
    expectNext(cron("0 9 1-31 * 1"), "2026-05-01T09:00:00", "2026-05-02T09:00:00");
    expectNext(cron("1-8/3,20 0 * * 7"), "2026-05-03T00:04:00", "2026-05-03T00:07:00");
    expectNext(cron("3-3/2 0 * * 0"), "2026-05-03T00:03:00", "2026-05-10T00:03:00");
    expectNext(cron("*/1000000000 * * * *"), "2026-05-01T00:00:00", "2026-05-01T01:00:00");
    expectNext(daily(2, 30, "America/New_York"), "2026-03-07T07:30:00", "2026-03-09T06:30:00");
    expectNext(daily(1, 30, "America/New_York"), "2026-11-01T05:29:59", "2026-11-01T05:30:00");
    expectNext(daily(1, 30, "America/New_York"), "2026-11-01T05:30:00", "2026-11-02T06:30:00");
    expectNext(daily(1, 45, "Australia/Lord_Howe"), "2026-04-04T14:45:00", "2026-04-05T15:15:00");
}
QByteArray snapshot(const QTemporaryDir& dir)
{
    QFile file(dir.filePath("schedules.json"));
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}
void durable()
{
    QTemporaryDir dir;
    qint64 now = utc("2026-10-30T12:00:00");
    auto clock = [&] { return now; };
    auto old = definition("legacy");
    old.firstAtUtcMs = now + 14LL * 86400000;
    const auto r = daily(1, 45, "America/New_York");
    const auto d = definition();
    QByteArray original;
    {
        Reminders store(dir.path(), clock);
        CHECK(store.create(old).hasValue());
        original = snapshot(dir);
        CHECK(QJsonDocument::fromJson(original).object()["format"].toInt() == 1);
    }
    {
        Reminders store(dir.path(), clock);
        auto view = store.listCalendar(scope);
        CHECK(view.hasValue() && view.value().size() == 1 && !view.value().front().calendar);
        CHECK(store.create(old).hasValue() && snapshot(dir) == original);
        CHECK(store.createCalendar(d, r).hasValue());
        CHECK(QJsonDocument::fromJson(snapshot(dir)).object()["format"].toInt() == 2);
        CHECK(store.listCalendar(QString(64, 'd')).value().isEmpty());
    }
    const auto first = utc("2026-10-31T05:45:00");
    const auto folded = utc("2026-11-01T05:45:00");
    now = utc("2026-11-01T06:15:00");
    {
        Reminders store(dir.path(), clock);
        // During the later copy of local 01:15, earlier 01:45 is already due.
        auto view = store.listCalendar(scope);
        CHECK(view.hasValue() && view.value().size() == 2);
        auto item = view.value().at(1);
        CHECK(item.calendar && item.calendar->timeZone == r.timeZone && item.entry.definition.intervalMs == 0);
        CHECK(item.entry.definition.firstAtUtcMs == first && item.entry.pendingAtUtcMs == folded);
        CHECK(item.entry.nextAtUtcMs == utc("2026-11-02T06:45:00"));
        CHECK(store.createCalendar(d, r).hasValue());
        CHECK(store.createCalendar(d, daily(2, 30)).error().code == pr::ErrorCode::ConfigConflict);
        CHECK(store.create(item.entry.definition).error().code == pr::ErrorCode::ConfigConflict);
    }
    now = utc("2026-11-06T11:15:00");
    const auto catchup = utc("2026-11-06T06:45:00");
    {
        Reminders store(dir.path(), clock);
        CHECK(store.list(scope).value().at(1).pendingAtUtcMs == folded);
        CHECK(store.acknowledge(scope, d.id, folded).hasValue());
        CHECK(store.list(scope).value().at(1).pendingAtUtcMs == catchup);
        CHECK(store.acknowledge(scope, d.id, folded).hasValue());
        CHECK(store.acknowledge(scope, d.id, catchup).hasValue());
        now = utc("2026-11-01T05:00:00");
        auto item = store.listCalendar(scope).value().at(1).entry;
        CHECK(!item.pendingAtUtcMs && item.lastAcknowledgedAtUtcMs == catchup);
        CHECK(store.cancel(scope, d.id).hasValue());
    }
    {
        Reminders store(dir.path(), clock);
        auto item = store.listCalendar(scope).value().at(1);
        CHECK(item.entry.cancelled && !item.entry.nextAtUtcMs && item.calendar);
        CHECK(store.createCalendar(d, r).hasValue() && store.cancel(scope, d.id).hasValue());
        store.retire();
        CHECK(store.listCalendar(scope).error().code == pr::ErrorCode::ServiceRetiring);
    }
}
void recurringWorkflows()
{
    QTemporaryDir directory;
    CHECK(directory.isValid());
    const auto anotherScope = QString(64, 'd');
    const RecurringWorkflowDefinition series{"series", scope, "workflow-chat", cron("*/5 * * * *")};
    qint64 now = utc("2026-12-10T00:03:12");
    const auto first = utc("2026-12-10T00:05:00");
    const auto second = utc("2026-12-10T00:10:00");
    const auto catchup = utc("2026-12-10T00:25:00");
    const auto next = utc("2026-12-10T00:30:00");
    auto clock = [&] { return now; };
    const auto current = [&](RecurringWorkflows& schedule) {
        const auto view = schedule.list(scope);
        CHECK(view.hasValue() && view.value().size() == 1);
        const auto item = view.value().front();
        CHECK(item.definition.id == series.id && item.definition.scope == series.scope &&
              item.definition.conversationId == series.conversationId &&
              item.definition.rule.kind == ReminderCalendarKind::Cron &&
              item.definition.rule.expression == series.rule.expression && item.definition.rule.timeZone == "UTC" &&
              item.firstAtUtcMs == first);
        return item;
    };
    {
        RecurringWorkflows schedule(directory.path(), clock);
        CHECK(schedule.create(series).hasValue() && schedule.create(series).hasValue());
        CHECK(schedule.list(anotherScope).value().isEmpty());
        CHECK(schedule.cancel(anotherScope, series.id).error().code == pr::ErrorCode::InvalidArgument);
        CHECK(schedule.acknowledge(anotherScope, series.id, first).error().code == pr::ErrorCode::InvalidArgument);
        CHECK(schedule.acknowledge(scope, series.id, first).error().code == pr::ErrorCode::ConfigConflict);
        auto changed = series;
        changed.rule = daily(9, 15);
        CHECK(schedule.create(changed).error().code == pr::ErrorCode::ConfigConflict);
        auto item = current(schedule);
        CHECK(item.nextAtUtcMs == first && !item.pendingAtUtcMs && !item.lastAcknowledgedAtUtcMs && !item.cancelled);
        CHECK(QJsonDocument::fromJson(snapshot(directory)).object()["format"].toInt() == 2);
        now = first + 1;
        item = current(schedule);
        CHECK(item.pendingAtUtcMs == first && item.nextAtUtcMs == second && !item.lastAcknowledgedAtUtcMs);
    }
    now = utc("2026-12-10T00:28:03");
    {
        RecurringWorkflows schedule(directory.path(), clock);
        auto item = current(schedule);
        CHECK(item.pendingAtUtcMs == first && item.nextAtUtcMs == second);
        CHECK(schedule.acknowledge(scope, series.id, catchup).error().code == pr::ErrorCode::ConfigConflict);
        CHECK(schedule.acknowledge(scope, series.id, first).hasValue());
        CHECK(schedule.acknowledge(scope, series.id, first).hasValue());
        item = current(schedule);
        CHECK(item.pendingAtUtcMs == catchup && item.nextAtUtcMs == next && item.lastAcknowledgedAtUtcMs == first);
        CHECK(schedule.acknowledge(scope, series.id, catchup).hasValue());
        now = utc("2026-12-10T00:01:00");
        item = current(schedule);
        CHECK(!item.pendingAtUtcMs && item.nextAtUtcMs == next && item.lastAcknowledgedAtUtcMs == catchup);
        CHECK(schedule.cancel(scope, series.id).hasValue() && schedule.cancel(scope, series.id).hasValue());
    }
    {
        Reminders reminders(directory.path(), clock);
        CHECK(reminders.list(scope).error().code == pr::ErrorCode::ConfigIo);
        RecurringWorkflows schedule(directory.path(), clock);
        const auto item = current(schedule);
        CHECK(item.cancelled && !item.pendingAtUtcMs && !item.nextAtUtcMs && item.lastAcknowledgedAtUtcMs == catchup);
        CHECK(schedule.create(series).hasValue() && current(schedule).cancelled);
        CHECK(schedule.acknowledge(scope, series.id, next).error().code == pr::ErrorCode::ConfigConflict);
        schedule.retire();
        CHECK(schedule.list(scope).error().code == pr::ErrorCode::ServiceRetiring);
    }
}
void rejection()
{
    QTemporaryDir dir;
    Reminders store(dir.path(), [] { return utc("2026-03-01T00:00:00"); });
    for (const auto& expr : {"0 0 0 * * *", "0 0 31 2 *", "0 0 * * JAN", "3/2 * * * *", "0 0 ? * *",
        "60 * * * *", "0 24 * * *", "*/0 * * * *", "0 0 * * 8", "0, * * * *", "0 0 4-2 * *",
        "0 0 * * 4L", "99999999999999999999 * * * *", "0 0 * 13 *"})
        CHECK(store.createCalendar(definition(), cron(expr)).error().code == pr::ErrorCode::InvalidArgument);
    CHECK(store.createCalendar(definition(), daily(4, 1, "City/NotHere")).error().code == pr::ErrorCode::InvalidArgument);
    CHECK(store.createCalendar(definition(), {ReminderCalendarKind::Weekly, "UTC", 0, 0, 0, {}}).error().code == pr::ErrorCode::InvalidArgument);
    CHECK(store.createCalendar(definition(), daily(24, 0)).error().code == pr::ErrorCode::InvalidArgument);
    auto d = definition();
    d.firstAtUtcMs = utc("2026-05-01T00:00:00");
    CHECK(store.createCalendar(d, daily(0, 0)).error().code == pr::ErrorCode::InvalidArgument);
    CHECK(store.list(scope).value().isEmpty());
}
void damagedCalendar()
{
    QTemporaryDir dir;
    const auto clock = [] { return utc("2026-10-31T00:00:00"); };
    {
        Reminders store(dir.path(), clock);
        CHECK(store.createCalendar(definition(), daily(1, 45)).hasValue());
    }
    auto document = QJsonDocument::fromJson(snapshot(dir)).object();
    auto entries = document["entries"].toArray();
    auto row = entries.first().toObject();
    auto rule = row["calendar"].toObject();
    rule["zone"] = "Invalid/Gone";
    row["calendar"] = rule;
    entries[0] = row;
    document["entries"] = entries;
    document["sha256"] = QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(entries).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    auto damaged = QJsonDocument(document).toJson(QJsonDocument::Compact);
    QFile file(dir.filePath("schedules.json"));
    CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(damaged) == damaged.size());
    file.close();
    Reminders store(dir.path(), clock);
    CHECK(store.list(scope).error().code == pr::ErrorCode::ConfigIo);
    CHECK(store.listCalendar(scope).error().code == pr::ErrorCode::ConfigIo);
    CHECK(snapshot(dir) == damaged);
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { calendarRules(); durable(); recurringWorkflows(); rejection(); damagedCalendar(); }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
