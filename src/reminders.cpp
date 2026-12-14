#include "reminders.hpp"
#include "reminder_calendar.hpp"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <optional>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
namespace {
constexpr qint64 maxTime = 253402300799999LL; // Last millisecond of UTC year 9999.
constexpr qint64 retentionMs = 30LL * 24 * 60 * 60 * 1000;
constexpr int scopeLimit = 128;
constexpr int globalLimit = 1024;
constexpr qint64 maxFile = Reminders::maxSnapshotBytes;
constexpr int checkClockMs = 30 * 1000;

struct Record {
    ReminderEntry entry;
    qint64 finished = 0;
    std::shared_ptr<const ReminderCalendar> calendar;
};
using Records = QVector<Record>;

[[noreturn]] void fail(pr::ErrorCode code, const char* reason) { throw pr::makeError(code, reason); }
[[noreturn]] void corrupt() { fail(pr::ErrorCode::ConfigIo, "Invalid reminder snapshot"); }

bool scopeOk(const QString& scope)
{
    return scope.size() == 64 && std::all_of(scope.begin(), scope.end(), [](QChar c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool idOk(const QString& id)
{
    return !id.isEmpty() && id.size() <= 128 && std::all_of(id.begin(), id.end(), [](QChar c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}
bool textOk(const QString& s, int limit)
{
    return s.size() <= limit && !s.trimmed().isEmpty() && QString::fromUtf8(s.toUtf8()) == s &&
        std::none_of(s.begin(), s.end(), [](QChar c) { return c.unicode() < 32 && c != '\t' && c != '\n' && c != '\r'; });
}
bool validMetadata(const ReminderDefinition& d)
{
    return scopeOk(d.scope) && idOk(d.id) && textOk(d.conversationId, 256) && textOk(d.title, 160) &&
        textOk(d.prompt, 4096);
}
bool valid(const ReminderDefinition& d)
{
    return validMetadata(d) && d.firstAtUtcMs > 0 && d.firstAtUtcMs <= maxTime && d.intervalMs <= maxTime &&
        (d.intervalMs == 0 || d.intervalMs >= minimumReminderIntervalMs);
}
bool validDraft(const ReminderDefinition& definition, bool calendar)
{
    return calendar ? validMetadata(definition) && !definition.firstAtUtcMs && !definition.intervalMs
                    : valid(definition);
}
bool same(const ReminderDefinition& a, const ReminderDefinition& b)
{
    return a.scope == b.scope && a.id == b.id && a.conversationId == b.conversationId && a.title == b.title &&
        a.prompt == b.prompt && a.firstAtUtcMs == b.firstAtUtcMs && a.intervalMs == b.intervalMs;
}
bool same(const ReminderCalendarRule& a, const ReminderCalendarRule& b)
{
    return a.kind == b.kind && a.timeZone == b.timeZone && a.hour == b.hour && a.minute == b.minute &&
        a.weekdays == b.weekdays && a.expression == b.expression;
}

qint64 after(qint64 time, qint64 interval)
{
    return interval && interval <= maxTime - time ? time + interval : 0;
}
bool valid(const Record& row)
{
    const auto& e = row.entry;
    const auto& d = e.definition;
    if (!valid(d) || (row.calendar && d.intervalMs)) return false;
    const auto aligned = [&](qint64 t) {
        return !t || (t >= d.firstAtUtcMs && t <= maxTime &&
                      (row.calendar || (d.intervalMs ? (t - d.firstAtUtcMs) % d.intervalMs == 0 : t == d.firstAtUtcMs)));
    };
    if (!aligned(e.nextAtUtcMs) || !aligned(e.pendingAtUtcMs) || !aligned(e.lastAcknowledgedAtUtcMs)) return false;
    if (e.pendingAtUtcMs && e.lastAcknowledgedAtUtcMs >= e.pendingAtUtcMs) return false;
    if (row.finished < 0 || row.finished > maxTime) return false;
    if (e.cancelled) return row.finished && !e.pendingAtUtcMs && !e.nextAtUtcMs;
    const auto latest = e.pendingAtUtcMs ? e.pendingAtUtcMs : e.lastAcknowledgedAtUtcMs;
    // Recorded UTC instants survive a tzdata update. Re-evaluating historical
    // local fields here would invalidate otherwise deliverable occurrences.
    if (row.calendar && latest)
        return (!e.nextAtUtcMs || e.nextAtUtcMs > latest) && (row.finished != 0) == (!e.nextAtUtcMs && !e.pendingAtUtcMs);
    const auto expected = latest ? after(latest, d.intervalMs) : d.firstAtUtcMs;
    return expected == e.nextAtUtcMs && (row.finished != 0) == (!expected && !e.pendingAtUtcMs);
}

QJsonObject encodeRule(const ReminderCalendarRule& r)
{
    const auto kind = r.kind == ReminderCalendarKind::Cron ? "cron" : r.kind == ReminderCalendarKind::Weekly ? "weekly" : "daily";
    return {{"kind", kind}, {"zone", r.timeZone}, {"hour", r.hour}, {"minute", r.minute},
        {"weekdays", static_cast<int>(r.weekdays)}, {"expression", r.expression}};
}
QJsonObject encode(const Record& row)
{
    const auto& e = row.entry;
    const auto& d = e.definition;
    QJsonObject obj{{"scope", d.scope}, {"id", d.id}, {"conversation", d.conversationId}, {"title", d.title},
        {"prompt", d.prompt}, {"first", QString::number(d.firstAtUtcMs)}, {"interval", QString::number(d.intervalMs)},
        {"next", QString::number(e.nextAtUtcMs)}, {"pending", QString::number(e.pendingAtUtcMs)},
        {"ack", QString::number(e.lastAcknowledgedAtUtcMs)}, {"cancelled", e.cancelled}, {"finished", QString::number(row.finished)}};
    if (row.calendar) obj.insert("calendar", encodeRule(row.calendar->rule()));
    return obj;
}
qint64 number(const QJsonValue& value)
{
    bool validNumber = false;
    const auto text = value.toString();
    const auto n = text.toLongLong(&validNumber);
    if (!validNumber || n < 0 || n > maxTime || QString::number(n) != text) corrupt();
    return n;
}
Record decode(const QJsonObject& obj, int format)
{
    ReminderDefinition d{obj["scope"].toString(), obj["id"].toString(), obj["conversation"].toString(),
        obj["title"].toString(), obj["prompt"].toString(), number(obj["first"]), number(obj["interval"])};
    const bool calendar = obj.contains("calendar");
    if (!obj["cancelled"].isBool() || obj.size() != (calendar ? 13 : 12) || (calendar && format != 2)) corrupt();
    Record row{{std::move(d), number(obj["next"]), number(obj["pending"]), number(obj["ack"]), obj["cancelled"].toBool()},
        number(obj["finished"])};
    if (calendar) {
        const auto value = obj["calendar"].toObject();
        ReminderCalendarRule r;
        const auto kind = value["kind"].toString();
        r.kind = kind == "cron" ? ReminderCalendarKind::Cron : kind == "weekly" ? ReminderCalendarKind::Weekly : ReminderCalendarKind::Daily;
        r.timeZone = value["zone"].toString();
        r.hour = value["hour"].toInt(-1);
        r.minute = value["minute"].toInt(-1);
        r.weekdays = static_cast<unsigned>(value["weekdays"].toInt(-1));
        r.expression = value["expression"].toString();
        if (encodeRule(r) != value) corrupt();
        try { row.calendar = std::make_shared<ReminderCalendar>(std::move(r)); }
        catch (const pr::ErrorInfo&) { corrupt(); }
    }
    if (!valid(row)) corrupt();
    return row;
}
QByteArray digest(const QByteArray& bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex(); }
QByteArray read(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() < 1 || file.size() > maxFile)
        fail(pr::ErrorCode::ConfigIo, "Cannot read reminder snapshot");
    const auto bytes = file.read(maxFile + 1);
    if (file.error() != QFile::NoError || bytes.size() != file.size() || bytes.size() > maxFile) corrupt();
    return bytes;
}
Records restore(const QByteArray& bytes)
{
    const auto document = QJsonDocument::fromJson(bytes).object();
    const int format = document["format"].toInt();
    if (document.size() != 3 || (format != 1 && format != 2) || !document["entries"].isArray()) corrupt();
    const auto entries = document["entries"].toArray();
    if (entries.size() > 2 * globalLimit || document["sha256"].toString().toLatin1() !=
        digest(QJsonDocument(entries).toJson(QJsonDocument::Compact))) corrupt();
    Records result;
    QSet<QString> keys;
    QHash<QString, int> scopeLive, scopeDone;
    int live = 0, done = 0;
    for (const auto& item : entries) {
        auto row = decode(item.toObject(), format);
        const auto& d = row.entry.definition;
        const auto key = d.scope + '/' + d.id;
        if (keys.contains(key) || ++(row.finished ? scopeDone : scopeLive)[d.scope] > scopeLimit ||
            ++(row.finished ? done : live) > globalLimit) corrupt();
        keys.insert(key);
        result.append(std::move(row));
    }
    return result;
}
int position(const Records& rows, const QString& scope, const QString& id)
{
    for (int i = 0; i < rows.size(); ++i) {
        const auto& d = rows[i].entry.definition;
        if (d.scope == scope && d.id == id) return i;
    }
    return -1;
}

int expectedPosition(const Records& rows, const ReminderCalendarEntry& expected)
{
    const auto& view = expected.entry;
    const auto& definition = view.definition;
    const auto index = position(rows, definition.scope, definition.id);
    if (index < 0) fail(pr::ErrorCode::InvalidArgument, "Unknown reminder in this history scope");
    const auto& current = rows.at(index);
    const auto& entry = current.entry;
    if (!same(entry.definition, definition) || entry.nextAtUtcMs != view.nextAtUtcMs ||
        entry.pendingAtUtcMs != view.pendingAtUtcMs || entry.lastAcknowledgedAtUtcMs != view.lastAcknowledgedAtUtcMs ||
        entry.cancelled != view.cancelled || bool(current.calendar) != expected.calendar.has_value() ||
        (current.calendar && !same(current.calendar->rule(), *expected.calendar))) {
        fail(pr::ErrorCode::ConfigConflict, "Reminder changed since it was selected");
    }
    return index;
}

bool cancelRecord(Records& rows, int index, qint64 now)
{
    if (rows.at(index).entry.cancelled) return false;
    auto row = rows.takeAt(index);
    row.entry.cancelled = true;
    row.entry.nextAtUtcMs = row.entry.pendingAtUtcMs = 0;
    row.finished = now;
    rows.append(std::move(row));
    return true;
}

std::shared_ptr<const ReminderCalendar> resolveTiming(ReminderDefinition& definition,
                                                       std::optional<ReminderCalendarRule> rule, qint64 after)
{
    std::shared_ptr<const ReminderCalendar> calendar;
    if (rule) {
        calendar = std::make_shared<ReminderCalendar>(std::move(*rule));
        definition.firstAtUtcMs = calendar->next(after);
    }
    if (definition.firstAtUtcMs <= after) fail(pr::ErrorCode::InvalidArgument, "Reminder must start in the future");
    return calendar;
}

bool advance(Records& rows, qint64 now)
{
    bool changed = false;
    for (auto& row : rows) {
        auto& e = row.entry;
        if (e.pendingAtUtcMs || !e.nextAtUtcMs || e.nextAtUtcMs > now) continue;
        if (row.calendar) {
            e.pendingAtUtcMs = std::max(e.nextAtUtcMs, row.calendar->latest(now));
            e.nextAtUtcMs = row.calendar->next(now);
        } else {
            const auto interval = e.definition.intervalMs;
            const auto latest = interval ? now - (now - e.nextAtUtcMs) % interval : e.nextAtUtcMs;
            e.pendingAtUtcMs = latest;
            e.nextAtUtcMs = after(latest, interval);
        }
        changed = true;
    }
    return changed;
}
bool prune(Records& rows, qint64 now)
{
    // Finished rows move to the end on transition. Retain the most recent
    // transitions even after a backward wall-clock adjustment.
    int retained = 0;
    QHash<QString, int> counts;
    bool changed = false;
    for (int i = rows.size() - 1; i >= 0; --i) {
        const auto& row = rows.at(i);
        if (!row.finished) continue;
        auto& local = counts[row.entry.definition.scope];
        if (now - row.finished >= retentionMs || local >= scopeLimit || retained >= globalLimit) {
            rows.removeAt(i);
            changed = true;
        } else {
            ++local;
            ++retained;
        }
    }
    return changed;
}
}

QByteArray Reminders::storeVersion(StoreKind kind)
{
    switch (kind) {
    case StoreKind::Reminders: return QByteArrayLiteral("1\n");
    case StoreKind::WorkflowSchedules: return QByteArrayLiteral("workflow-schedules/1\n");
    case StoreKind::RecurringWorkflowSchedules: return QByteArrayLiteral("workflow-recurring-schedules/1\n");
    }
    return {};
}

bool Reminders::validSnapshot(const QByteArray& bytes)
{
    if (bytes.isEmpty() || bytes.size() > maxSnapshotBytes ||
        QJsonDocument::fromJson(bytes).toJson(QJsonDocument::Compact) != bytes) return false;
    try { restore(bytes); }
    catch (const pr::ErrorInfo&) { return false; }
    return true;
}

struct Reminders::State {
    State(const QString& directory, std::function<qint64()> clock, StoreKind kind)
        : path(QDir(directory).filePath("schedules.json")), lock(QDir(directory).filePath("writer.lock")), clock(std::move(clock)), kind(kind)
    {
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, &timer, [this] {
            transaction<void>([](Records&, qint64, bool&) { return pr::Result<void>::success(); });
        });
        try {
            if (!QDir::isAbsolutePath(directory) || !QDir().mkpath(directory))
                fail(pr::ErrorCode::ConfigIo, "Cannot open reminder directory");
            lock.setStaleLockTime(0);
            if (!lock.tryLock(0)) fail(pr::ErrorCode::ConfigConflict, "Cannot acquire reminder writer lock");
            const auto marker = QDir(directory).filePath("store.version");
            const auto version = storeVersion(kind);
            const bool established = QFileInfo::exists(marker);
            if (established) {
                const auto actual = read(marker);
                if (actual != version) {
                    // A different scheduler owns this directory and may still mount it.
                    if (actual == storeVersion(StoreKind::Reminders) || actual == storeVersion(StoreKind::WorkflowSchedules) ||
                        actual == storeVersion(StoreKind::RecurringWorkflowSchedules)) lock.unlock();
                    corrupt();
                }
            }
            if (QFileInfo::exists(path)) {
                const auto bytes = read(path);
                rows = restore(bytes);
                fingerprint = digest(bytes);
                rememberFile();
            } else {
                if (established) fail(pr::ErrorCode::ConfigIo, "Established reminder snapshot is missing");
                save({});
            }
            if (!established) {
                QSaveFile file(marker);
                if (!file.open(QIODevice::WriteOnly) || file.write(version) != version.size() || !file.commit())
                    fail(pr::ErrorCode::ConfigIo, "Cannot initialize reminder store");
            }
            arm(this->clock());
        } catch (const pr::ErrorInfo& e) { startupError = e; }
    }
    QString path;
    QLockFile lock;
    std::function<qint64()> clock;
    const StoreKind kind;
    QTimer timer;
    Records rows;
    QByteArray fingerprint;
    qint64 size = 0;
    QDateTime modified;
    std::optional<pr::ErrorInfo> startupError;
    bool retired = false;

    void rememberFile()
    {
        const QFileInfo info(path);
        size = info.size();
        modified = info.lastModified();
    }
    void verifyFile(bool beforeWrite)
    {
        const QFileInfo info(path);
        if (beforeWrite || !info.exists() || info.size() != size || info.lastModified() != modified) {
            if (digest(read(path)) != fingerprint) fail(pr::ErrorCode::ConfigIo, "Reminder snapshot changed on disk");
            rememberFile();
        }
    }
    void save(const Records& candidate)
    {
        QJsonArray entries;
        for (const auto& row : candidate) entries.append(encode(row));
        const auto checksum = digest(QJsonDocument(entries).toJson(QJsonDocument::Compact));
        const bool hasCalendar = std::any_of(candidate.begin(), candidate.end(), [](const Record& r) { return bool(r.calendar); });
        const auto bytes = QJsonDocument(QJsonObject{{"format", hasCalendar ? 2 : 1}, {"entries", entries},
            {"sha256", QString::fromLatin1(checksum)}}).toJson(QJsonDocument::Compact);
        if (bytes.size() > maxFile) fail(pr::ErrorCode::StepLimitExceeded, "Reminder snapshot size limit reached");
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            fail(pr::ErrorCode::ConfigIo, "Cannot commit reminder snapshot");
        fingerprint = digest(bytes);
        rememberFile();
    }
    void arm(qint64 now)
    {
        if (now <= 0 || now > maxTime) { timer.start(checkClockMs); return; }
        qint64 nearest = maxTime;
        bool scheduled = false;
        for (const auto& row : rows) {
            const auto& e = row.entry;
            if (e.pendingAtUtcMs || !e.nextAtUtcMs) continue;
            nearest = std::min(nearest, e.nextAtUtcMs);
            scheduled = true;
        }
        // Sampling wall time periodically also detects a forward system-clock
        // jump when the next real-time delay was computed before the jump.
        if (scheduled) timer.start(static_cast<int>(std::clamp<qint64>(nearest - now, 1, checkClockMs)));
        else timer.stop();
    }
    template<class T, class F> pr::Result<T> transaction(F action)
    {
        using Result = pr::Result<T>;
        if (QThread::currentThread() != timer.thread())
            return Result::failure(pr::makeError(pr::ErrorCode::WrongThread, "Reminder calls require the owner thread"));
        if (retired) return Result::failure(pr::makeError(pr::ErrorCode::ServiceRetiring, "Reminders are retiring"));
        if (startupError) return Result::failure(*startupError);
        try {
            const auto now = clock();
            if (now <= 0 || now > maxTime) fail(pr::ErrorCode::ClockClosed, "Unsupported reminder clock");
            verifyFile(false);
            auto candidate = rows;
            bool changed = prune(candidate, now);
            changed = advance(candidate, now) || changed;
            auto result = action(candidate, now, changed);
            if (!result.hasValue()) return result;
            if (changed) {
                prune(candidate, now);
                verifyFile(true);
                save(candidate);
                rows.swap(candidate);
            }
            arm(now);
            return result;
        } catch (const pr::ErrorInfo& e) {
            if ((e.code == pr::ErrorCode::ConfigIo || e.code == pr::ErrorCode::ClockClosed) && !timer.isActive())
                timer.start(checkClockMs);
            return Result::failure(e);
        }
    }
};

Reminders::Reminders(QString directory, std::function<qint64()> clock, StoreKind kind)
    : state_(std::make_unique<State>(directory, std::move(clock), kind)) {}
Reminders::~Reminders() = default;
void Reminders::retire()
{
    state_->retired = true;
    state_->timer.stop();
    if (state_->lock.isLocked()) state_->lock.unlock();
}

pr::Result<void> Reminders::create(ReminderDefinition d)
{
    return add(std::move(d), {});
}
pr::Result<void> Reminders::createCalendar(ReminderDefinition d, ReminderCalendarRule r)
{
    return add(std::move(d), std::move(r));
}
pr::Result<void> Reminders::add(ReminderDefinition d, std::optional<ReminderCalendarRule> rule)
{
    return state_->transaction<void>([&](Records& rows, qint64 now, bool& changed) {
        if (!validDraft(d, rule.has_value()))
            fail(pr::ErrorCode::InvalidArgument, "Invalid reminder definition");
        const auto index = position(rows, d.scope, d.id);
        if (index >= 0) {
            const auto& existing = rows.at(index);
            if (rule) d.firstAtUtcMs = existing.entry.definition.firstAtUtcMs;
            if (!same(existing.entry.definition, d) || bool(existing.calendar) != rule.has_value() ||
                (rule && !same(existing.calendar->rule(), *rule)))
                fail(pr::ErrorCode::ConfigConflict, "Reminder ID already has a different definition");
            return pr::Result<void>::success();
        }
        auto calendar = resolveTiming(d, std::move(rule), now);
        int live = 0, local = 0;
        for (const auto& row : rows) if (!row.finished) {
            ++live;
            if (row.entry.definition.scope == d.scope) ++local;
        }
        if (live >= globalLimit || local >= scopeLimit)
            fail(pr::ErrorCode::StepLimitExceeded, "Too many active reminders; cancel an existing reminder");
        const auto first = d.firstAtUtcMs;
        rows.append(Record{{std::move(d), first}, 0, std::move(calendar)});
        changed = true;
        return pr::Result<void>::success();
    });
}
pr::Result<QVector<ReminderCalendarEntry>> Reminders::listCalendar(const QString& scope)
{
    return state_->transaction<QVector<ReminderCalendarEntry>>([&](Records& rows, qint64, bool&) {
        if (!scopeOk(scope)) fail(pr::ErrorCode::InvalidArgument, "Invalid reminder history scope");
        QVector<ReminderCalendarEntry> output;
        for (const auto& row : rows) if (row.entry.definition.scope == scope) {
            ReminderCalendarEntry view{row.entry, {}};
            if (row.calendar) view.calendar = row.calendar->rule();
            output.append(std::move(view));
        }
        return pr::Result<QVector<ReminderCalendarEntry>>::success(std::move(output));
    });
}
pr::Result<QVector<ReminderEntry>> Reminders::list(const QString& scope)
{
    return state_->transaction<QVector<ReminderEntry>>([&](Records& rows, qint64, bool&) {
        if (!scopeOk(scope)) fail(pr::ErrorCode::InvalidArgument, "Invalid reminder history scope");
        QVector<ReminderEntry> output;
        for (const auto& row : rows) if (row.entry.definition.scope == scope) output.append(row.entry);
        return pr::Result<QVector<ReminderEntry>>::success(std::move(output));
    });
}
pr::Result<void> Reminders::cancel(const QString& scope, const QString& id)
{
    return state_->transaction<void>([&](Records& rows, qint64 now, bool& changed) {
        const auto index = position(rows, scope, id);
        if (index < 0) fail(pr::ErrorCode::InvalidArgument, "Unknown reminder in this history scope");
        changed = cancelRecord(rows, index, now) || changed;
        return pr::Result<void>::success();
    });
}

pr::Result<void> Reminders::update(const ReminderCalendarEntry& expected, ReminderEdit edit)
{
    return state_->transaction<void>([&](Records& rows, qint64 now, bool& changed) {
        if (state_->kind != StoreKind::Reminders)
            fail(pr::ErrorCode::InvalidArgument, "Only conversation reminders can be edited");
        auto& row = rows[expectedPosition(rows, expected)];
        if (row.finished) fail(pr::ErrorCode::ConfigConflict, "Reminder has already ended");
        auto definition = row.entry.definition;
        definition.title = std::move(edit.title);
        definition.prompt = std::move(edit.prompt);
        if (edit.timing) {
            if (row.entry.pendingAtUtcMs)
                fail(pr::ErrorCode::ConfigConflict, "A reminder occurrence is awaiting delivery");
            auto& timing = *edit.timing;
            definition.firstAtUtcMs = timing.firstAtUtcMs;
            definition.intervalMs = timing.intervalMs;
            if (!validDraft(definition, timing.calendar.has_value()))
                fail(pr::ErrorCode::InvalidArgument, "Invalid reminder definition");
            // A replacement must not reuse an acknowledged occurrence after a clock rollback.
            auto calendar = resolveTiming(definition, std::move(timing.calendar),
                                          std::max(now, row.entry.lastAcknowledgedAtUtcMs));
            row.entry.nextAtUtcMs = definition.firstAtUtcMs;
            row.entry.lastAcknowledgedAtUtcMs = 0;
            row.calendar = std::move(calendar);
            changed = true;
        } else if (!validMetadata(definition)) {
            fail(pr::ErrorCode::InvalidArgument, "Invalid reminder title or prompt");
        }
        changed = !same(row.entry.definition, definition) || changed;
        row.entry.definition = std::move(definition);
        return pr::Result<void>::success();
    });
}

pr::Result<void> Reminders::cancel(const ReminderCalendarEntry& expected)
{
    return state_->transaction<void>([&](Records& rows, qint64 now, bool& changed) {
        if (state_->kind != StoreKind::Reminders)
            fail(pr::ErrorCode::InvalidArgument, "Only conversation reminders can be managed");
        const auto index = expectedPosition(rows, expected);
        if (rows.at(index).finished && !rows.at(index).entry.cancelled)
            fail(pr::ErrorCode::ConfigConflict, "Reminder has already ended");
        changed = cancelRecord(rows, index, now) || changed;
        return pr::Result<void>::success();
    });
}

pr::Result<void> Reminders::acknowledge(const QString& scope, const QString& id, qint64 due)
{
    return state_->transaction<void>([&](Records& rows, qint64 now, bool& changed) {
        const auto index = position(rows, scope, id);
        if (index < 0 || due <= 0 || due > maxTime) fail(pr::ErrorCode::InvalidArgument, "Invalid reminder occurrence");
        auto& e = rows[index].entry;
        if (due == e.lastAcknowledgedAtUtcMs) return pr::Result<void>::success();
        if (due != e.pendingAtUtcMs) fail(pr::ErrorCode::ConfigConflict, "Reminder occurrence is not pending");
        e.lastAcknowledgedAtUtcMs = due;
        e.pendingAtUtcMs = 0;
        if (!e.nextAtUtcMs) {
            auto row = rows.takeAt(index);
            row.finished = now;
            rows.append(std::move(row));
        }
        changed = true;
        return pr::Result<void>::success();
    });
}
