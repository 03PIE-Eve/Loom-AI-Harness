#include "reminders.hpp"
#include "service.hpp"
#include <loom_ai/scheduled_workflow.hpp>
#include <loom_ai/scheduled_workflow_calendar.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QThread>
#include <future>
#include <stdexcept>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace pr = plugin_runtime;
using namespace loom_ai::ports;
using Code = pr::ErrorCode;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
namespace {
const QString a(64, 'a'), b(64, 'b');
constexpr qint64 start = 1800000000000LL, minute = 60000;
ReminderDefinition def(QString scope, QString id, qint64 first, qint64 interval = 0)
{
    return {scope, id, "conversation", "提醒", "只在本地通知中显示的正文", first, interval};
}
template<class T> void failure(const pr::Result<T>& result, Code code)
{
    CHECK(!result.hasValue() && result.error().code == code);
}
ReminderEntry single(ReminderPort& store, const QString& scope)
{
    auto data = store.list(scope);
    CHECK(data.hasValue() && data.value().size() == 1);
    return data.value().front();
}
ReminderCalendarEntry singleCalendar(ReminderCalendarPort& store, const QString& scope)
{
    auto data = store.listCalendar(scope);
    CHECK(data.hasValue() && data.value().size() == 1);
    return data.value().front();
}
ScheduledWorkflowEntry singleWorkflow(ScheduledWorkflowPort& store, const QString& scope)
{
    auto data = store.list(scope);
    CHECK(data.hasValue() && data.value().size() == 1);
    return data.value().front();
}
template<class F> void wait(F ready)
{
    QElapsedTimer elapsed;
    elapsed.start();
    while (!ready() && elapsed.elapsed() < 4000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    CHECK(ready());
}
QByteArray read(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}
void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size());
}

void timing()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    qint64 now = start;
    auto clock = [&] { return now; };
    auto once = def(a, "shared-id", start + minute);
    auto recurring = def(b, "shared-id", start + minute, minute);
    {
        Reminders store(dir.path(), clock);
        CHECK(store.create(once).hasValue() && store.create(recurring).hasValue());
        auto changed = once;
        changed.prompt = "changed";
        failure(store.create(changed), Code::ConfigConflict);
        failure(store.create(def(a, "late", now)), Code::InvalidArgument);
        failure(store.create(def(a, "short", now + 1, minute - 1)), Code::InvalidArgument);
        failure(store.list(""), Code::InvalidArgument);
        failure(store.cancel(b, "unknown"), Code::InvalidArgument);
        CHECK(single(store, b).definition.scope == b && single(store, a).definition.scope == a);
        now += 4 * minute + 123;
        auto due = single(store, a);
        CHECK(due.pendingAtUtcMs == once.firstAtUtcMs && due.nextAtUtcMs == 0 && due.lastAcknowledgedAtUtcMs == 0);
        auto repeat = single(store, b);
        CHECK(repeat.pendingAtUtcMs == start + 4 * minute && repeat.nextAtUtcMs == start + 5 * minute);
        CHECK(store.create(once).hasValue());
        failure(store.acknowledge(a, once.id, repeat.pendingAtUtcMs), Code::ConfigConflict);
        CHECK(single(store, a).pendingAtUtcMs == once.firstAtUtcMs);
    }
    now += 10 * minute;
    {
        Reminders store(dir.path(), clock);
        CHECK(single(store, a).pendingAtUtcMs == once.firstAtUtcMs);
        CHECK(single(store, b).pendingAtUtcMs == start + 4 * minute);
        CHECK(store.acknowledge(a, once.id, once.firstAtUtcMs).hasValue());
        CHECK(store.create(once).hasValue() && store.acknowledge(a, once.id, once.firstAtUtcMs).hasValue());
        CHECK(single(store, a).lastAcknowledgedAtUtcMs == once.firstAtUtcMs && !single(store, a).pendingAtUtcMs);
        auto acknowledged = start + 4 * minute;
        CHECK(store.acknowledge(b, recurring.id, acknowledged).hasValue());
        CHECK(single(store, b).pendingAtUtcMs == start + 14 * minute);
        CHECK(store.acknowledge(b, recurring.id, acknowledged).hasValue());
        now = start;
        CHECK(single(store, b).pendingAtUtcMs == start + 14 * minute);
        CHECK(store.acknowledge(b, recurring.id, start + 14 * minute).hasValue());
        CHECK(single(store, b).nextAtUtcMs == start + 15 * minute && !single(store, b).pendingAtUtcMs);
        now = start + 25 * minute;
    }
    {
        Reminders store(dir.path(), clock);
        CHECK(single(store, b).pendingAtUtcMs == now);
        CHECK(store.cancel(b, recurring.id).hasValue() && store.cancel(b, recurring.id).hasValue());
        CHECK(single(store, b).cancelled && !single(store, b).pendingAtUtcMs && !single(store, b).nextAtUtcMs);
        failure(store.acknowledge(b, recurring.id, now), Code::ConfigConflict);
        CHECK(store.create(recurring).hasValue() && single(store, b).cancelled);
        now += 31LL * 24 * 60 * minute;
        CHECK(store.list(a).value().isEmpty() && store.list(b).value().isEmpty());
        failure(store.create(once), Code::InvalidArgument);
    }
}
void capacity()
{
    QTemporaryDir dir;
    qint64 now = start;
    Reminders store(dir.path(), [&] { return now; });
    for (int i = 0; i < 128; ++i) CHECK(store.create(def(a, QString::number(i), now + 10)).hasValue());
    failure(store.create(def(a, "extra", now + 1)), Code::StepLimitExceeded);
    CHECK(store.create(def(b, "extra", now + 1)).hasValue());
    for (int i = 0; i < 128; ++i) CHECK(store.cancel(a, QString::number(i)).hasValue());
    CHECK(store.create(def(a, "new", now + 1)).hasValue());
    ++now;
    CHECK(store.acknowledge(a, "new", now).hasValue());
    const auto rows = store.list(a).value();
    CHECK(rows.size() == 128 && rows.front().definition.id == "1" && rows.back().definition.id == "new");
}

void management()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    qint64 now = start;
    const auto clock = [&] { return now; };
    const auto fileName = dir.filePath("schedules.json");
    auto definition = def(a, "same-id", now + 3 * minute, minute);
    auto other = def(b, definition.id, now + 4 * minute);
    other.conversationId = "other-conversation";
    const ReminderEdit edited{"新标题", "新正文", {}};
    ReminderCalendarEntry beforeCancel;
    {
        Reminders store(dir.path(), clock);
        CHECK(store.create(definition).hasValue() && store.create(other).hasValue());
        const auto original = singleCalendar(store, a);
        auto foreign = original;
        foreign.entry.definition.conversationId = other.conversationId;
        failure(store.update(foreign, edited), Code::ConfigConflict);
        failure(store.cancel(foreign), Code::ConfigConflict);
        CHECK(singleCalendar(store, b).entry.definition.title == other.title);

        const auto pristine = read(fileName);
        auto unsafe = edited;
        unsafe.timing = ReminderTiming{now - 1, 0, {}};
        failure(store.update(original, unsafe), Code::InvalidArgument);
        unsafe.timing = ReminderTiming{now + minute, minute - 1, {}};
        failure(store.update(original, unsafe), Code::InvalidArgument);
        CHECK(read(fileName) == pristine);
        failure(store.update(original, {"", "still text", {}}), Code::InvalidArgument);

        HANDLE pin = CreateFileW(reinterpret_cast<LPCWSTR>(fileName.utf16()), GENERIC_READ, FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(pin != INVALID_HANDLE_VALUE);
        const auto blocked = store.update(original, edited);
        CloseHandle(pin);
        failure(blocked, Code::ConfigIo);
        CHECK(read(fileName) == pristine);

        CHECK(store.update(original, edited).hasValue());
        const auto saved = singleCalendar(store, a);
        CHECK(saved.entry.definition.title == edited.title && saved.entry.definition.prompt == edited.prompt);
        CHECK(saved.entry.nextAtUtcMs == definition.firstAtUtcMs &&
              saved.entry.definition.intervalMs == definition.intervalMs && !saved.calendar);
        failure(store.update(original, edited), Code::ConfigConflict);
        failure(store.cancel(original), Code::ConfigConflict);
        const auto afterEdit = read(fileName);
        CHECK(store.update(saved, edited).hasValue());
        CHECK(read(fileName) == afterEdit);

        now = definition.firstAtUtcMs;
        failure(store.cancel(saved), Code::ConfigConflict);
        const auto pending = singleCalendar(store, a);
        CHECK(pending.entry.pendingAtUtcMs == now && pending.entry.nextAtUtcMs == now + minute);
        auto nonPendingEdit = edited;
        nonPendingEdit.timing = ReminderTiming{now + minute, 0, {}};
        failure(store.update(pending, nonPendingEdit), Code::ConfigConflict);
        CHECK(store.update(pending, {"等待接收", "更新后的回复", {}}).hasValue());
        const auto editedPending = singleCalendar(store, a);
        CHECK(editedPending.entry.pendingAtUtcMs == pending.entry.pendingAtUtcMs &&
              editedPending.entry.nextAtUtcMs == pending.entry.nextAtUtcMs);
        CHECK(store.acknowledge(a, definition.id, now).hasValue());
        const auto acknowledged = singleCalendar(store, a);
        CHECK(acknowledged.entry.lastAcknowledgedAtUtcMs == definition.firstAtUtcMs);

        now = start;
        auto replace = edited;
        replace.timing = ReminderTiming{definition.firstAtUtcMs, 0, {}};
        failure(store.update(acknowledged, replace), Code::InvalidArgument);
        replace.timing = ReminderTiming{0, 0, ReminderCalendarRule{ReminderCalendarKind::Daily, "UTC", 9, 15, 0, {}}};
        CHECK(store.update(acknowledged, replace).hasValue());
        beforeCancel = singleCalendar(store, a);
        CHECK(beforeCancel.entry.definition.id == definition.id &&
              beforeCancel.entry.definition.conversationId == definition.conversationId);
        CHECK(beforeCancel.calendar && beforeCancel.calendar->kind == ReminderCalendarKind::Daily &&
              beforeCancel.calendar->timeZone == "UTC" && beforeCancel.entry.nextAtUtcMs > definition.firstAtUtcMs);
        CHECK(!beforeCancel.entry.pendingAtUtcMs && !beforeCancel.entry.lastAcknowledgedAtUtcMs &&
              !beforeCancel.entry.definition.intervalMs);
        failure(store.acknowledge(a, definition.id, definition.firstAtUtcMs), Code::ConfigConflict);
        CHECK(QJsonDocument::fromJson(read(fileName)).object()["format"] == 2);
    }
    {
        Reminders reopened(dir.path(), clock);
        auto staleRule = beforeCancel;
        staleRule.calendar->hour = 8;
        failure(reopened.update(staleRule, edited), Code::ConfigConflict);
        failure(reopened.cancel(staleRule), Code::ConfigConflict);
        CHECK(reopened.cancel(beforeCancel).hasValue());
        const auto cancelled = singleCalendar(reopened, a);
        CHECK(cancelled.entry.cancelled && cancelled.calendar && !cancelled.entry.nextAtUtcMs);
        CHECK(reopened.cancel(cancelled).hasValue());
        failure(reopened.update(cancelled, edited), Code::ConfigConflict);
        CHECK(!singleCalendar(reopened, b).entry.cancelled);
        reopened.retire();
        failure(reopened.update(cancelled, edited), Code::ServiceRetiring);
    }

    Reminders workflows(dir.filePath("workflow"), clock, Reminders::StoreKind::WorkflowSchedules);
    CHECK(workflows.create(definition).hasValue());
    const auto scheduled = singleCalendar(workflows, a);
    failure(workflows.update(scheduled, edited), Code::InvalidArgument);
    failure(workflows.cancel(scheduled), Code::InvalidArgument);
    CHECK(!singleCalendar(workflows, a).entry.cancelled);
}

void recovery()
{
    QTemporaryDir dir;
    qint64 now = start;
    auto clock = [&] { return now; };
    const auto fileName = dir.filePath("schedules.json");
    QByteArray good;
    {
        Reminders owner(dir.path(), clock);
        Reminders other(dir.path(), clock);
        failure(other.list(a), Code::ConfigConflict);
        CHECK(owner.create(def(a, "one", now + 1)).hasValue());
        good = read(fileName);
        HANDLE pinned = CreateFileW(reinterpret_cast<LPCWSTR>(fileName.utf16()), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(pinned != INVALID_HANDLE_VALUE);
        ++now;
        const auto pending = owner.list(a);
        const auto rejected = owner.create(def(b, "lost", now + 1));
        CloseHandle(pinned);
        failure(pending, Code::ConfigIo);
        failure(rejected, Code::ConfigIo);
        CHECK(read(fileName) == good && owner.list(b).value().isEmpty());
        CHECK(single(owner, a).pendingAtUtcMs == now);
        good = read(fileName);
        write(fileName, "{broken");
        failure(owner.list(a), Code::ConfigIo);
        failure(owner.cancel(a, "one"), Code::ConfigIo);
        CHECK(read(fileName) == "{broken");
        write(fileName, good);
        CHECK(single(owner, a).pendingAtUtcMs == now);
        auto wrong = std::async(std::launch::async, [&] { return owner.list(a); });
        failure(wrong.get(), Code::WrongThread);
        owner.retire();
        failure(owner.list(a), Code::ServiceRetiring);
        Reminders again(dir.path(), clock);
        CHECK(single(again, a).pendingAtUtcMs == now);
    }
    auto malformed = QJsonDocument::fromJson(good).object();
    auto rows = malformed["entries"].toArray();
    auto first = rows.first().toObject();
    first["next"] = QString::number(now + 1);
    rows[0] = first;
    malformed["entries"] = rows;
    malformed["sha256"] = QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(rows).toJson(QJsonDocument::Compact),
        QCryptographicHash::Sha256).toHex());
    write(fileName, QJsonDocument(malformed).toJson(QJsonDocument::Compact));
    {
        Reminders corrupt(dir.path(), clock);
        failure(corrupt.list(a), Code::ConfigIo);
        failure(corrupt.create(def(b, "other", now + 1)), Code::ConfigIo);
    }
    CHECK(QFile::remove(fileName));
    Reminders absent(dir.path(), clock);
    failure(absent.list(a), Code::ConfigIo);
    CHECK(!QFile::exists(fileName));
}

void mountedTimer()
{
    QTemporaryDir dir;
    auto scheduler = std::make_shared<pr::qt::QtScheduler>();
    pr::Kernel kernel(scheduler);
    const auto registry = kernel.services();
    const auto runtime = kernel.registerPlugin("reminder-test", activateHarness).value();
    const auto stateDir = dir.filePath("separate");
    auto config = QJsonDocument(QJsonObject{{"journalDir", dir.filePath("actions")}, {"reminderDir", stateDir}})
        .toJson(QJsonDocument::Compact).toStdString();
    auto owner = kernel.mount(runtime, config).value();
    const auto workflows = [&] { return registry.find<ScheduledWorkflowPort>({scheduledWorkflowKey}); };
    const auto recurring = [&] { return registry.find<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey}); };
    const auto manager = [&] { return registry.find<ReminderManagementPort>({reminderManagementKey}); };
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue() && manager().hasValue() &&
                      workflows().hasValue() && recurring().hasValue(); });
    const RecurringWorkflowDefinition series{"clock", a, "recurring-conversation",
        {ReminderCalendarKind::Daily, "UTC", 9, 15, 0, {}}};
    CHECK(recurring().value().withService([&](ScheduledWorkflowCalendarPort& service) {
        CHECK(service.create(series).hasValue());
        const auto entries = service.list(a);
        CHECK(entries.hasValue() && entries.value().size() == 1 && entries.value().front().nextAtUtcMs > 0);
    }).hasValue());
    auto port = registry.find<ReminderPort>({reminderKey}).value();
    const auto due = QDateTime::currentMSecsSinceEpoch() + 350;
    auto definition = def(a, "clock", due);
    const ScheduledWorkflowDefinition scheduled{"clock", a, "workflow-conversation", due};
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        CHECK(service.create(scheduled).hasValue() && service.create(scheduled).hasValue());
        auto changed = scheduled;
        changed.conversationId = "other-conversation";
        failure(service.create(changed), Code::ConfigConflict);
        const auto entry = singleWorkflow(service, a);
        CHECK(entry.definition.id == scheduled.id && entry.definition.scope == a &&
              entry.definition.conversationId == scheduled.conversationId && entry.definition.dueAtUtcMs == due &&
              !entry.lastAcknowledgedAtUtcMs && !entry.cancelled);
        CHECK(service.list(b).value().isEmpty());
        failure(service.list(""), Code::InvalidArgument);
        failure(service.cancel(b, scheduled.id), Code::InvalidArgument);
        failure(service.acknowledge(b, scheduled.id, due), Code::InvalidArgument);
        failure(service.create({"late", a, "workflow-conversation", QDateTime::currentMSecsSinceEpoch()}), Code::InvalidArgument);
    }).hasValue());
    CHECK(port.withService([&](ReminderPort& service) { CHECK(service.create(definition).hasValue()); }).hasValue());
    const auto snapshot = QDir(stateDir).filePath("schedules.json");
    // No ReminderPort call advances this occurrence; only the actual Qt timer can publish it.
    wait([&] {
        auto entries = QJsonDocument::fromJson(read(snapshot)).object()["entries"].toArray();
        return entries.size() == 1 && entries.first().toObject()["pending"].toString().toLongLong() == definition.firstAtUtcMs;
    });
    const auto scheduledDir = dir.filePath("actions/workflow-schedules");
    const auto workflowSnapshot = QDir(scheduledDir).filePath("schedules.json");
    wait([&] {
        const auto entries = QJsonDocument::fromJson(read(workflowSnapshot)).object()["entries"].toArray();
        return entries.size() == 1 && entries.first().toObject()["pending"].toString().toLongLong() == due;
    });
    CHECK(read(QDir(stateDir).filePath("store.version")) == "1\n");
    CHECK(read(QDir(scheduledDir).filePath("store.version")) == "workflow-schedules/1\n");
    const auto recurringDirectory = QDir(dir.filePath("actions")).filePath("workflow-recurring-schedules");
    CHECK(read(QDir(recurringDirectory).filePath("store.version")) == "workflow-recurring-schedules/1\n");
    const auto recurringSnapshot = read(QDir(recurringDirectory).filePath("schedules.json"));
    CHECK(recurringSnapshot.contains("recurring-conversation") && !recurringSnapshot.contains(definition.prompt.toUtf8()));
    CHECK(!read(snapshot).contains("workflow-conversation") && !read(workflowSnapshot).contains("recurring-conversation") &&
          !read(workflowSnapshot).contains(definition.prompt.toUtf8()));
    auto stopped = owner.stop();
    wait([&] { return stopped.isReady(); });
    CHECK(stopped.tryResult()->value().quiescent && !registry.find<ReminderPort>({reminderKey}).hasValue() &&
          !manager().hasValue() && !workflows().hasValue() && !recurring().hasValue());
    auto reload = kernel.mount(runtime, config).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue() && manager().hasValue() &&
                      workflows().hasValue() && recurring().hasValue(); });
    CHECK(recurring().value().withService([&](ScheduledWorkflowCalendarPort& service) {
        const auto entries = service.list(a);
        CHECK(entries.hasValue() && entries.value().size() == 1 && entries.value().front().definition.conversationId == series.conversationId);
        CHECK(service.cancel(a, series.id).hasValue());
    }).hasValue());
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        CHECK(singleWorkflow(service, a).pendingAtUtcMs == due);
        failure(service.acknowledge(a, scheduled.id, due + 1), Code::ConfigConflict);
        CHECK(service.create(scheduled).hasValue() && service.acknowledge(a, scheduled.id, due).hasValue() &&
              service.acknowledge(a, scheduled.id, due).hasValue());
        auto delivered = singleWorkflow(service, a);
        CHECK(delivered.lastAcknowledgedAtUtcMs == due && !delivered.pendingAtUtcMs && !delivered.cancelled);
        const ScheduledWorkflowDefinition future{scheduled.id, b, "scope-b", QDateTime::currentMSecsSinceEpoch() + minute};
        CHECK(service.create(future).hasValue() && service.cancel(b, future.id).hasValue() && service.cancel(b, future.id).hasValue());
        failure(service.acknowledge(b, future.id, future.dueAtUtcMs), Code::ConfigConflict);
        CHECK(singleWorkflow(service, b).cancelled && !singleWorkflow(service, b).pendingAtUtcMs);
    }).hasValue());
    CHECK(registry.find<ReminderPort>({reminderKey}).value().withService([&](ReminderPort& service) {
        CHECK(single(service, a).pendingAtUtcMs == definition.firstAtUtcMs);
        CHECK(service.acknowledge(a, "clock", definition.firstAtUtcMs).hasValue());
    }).hasValue());
    auto secondStop = reload.stop();
    wait([&] { return secondStop.isReady(); });
    const auto actionDir = dir.filePath("actions");
    auto defaultConfig = QJsonDocument(QJsonObject{{"journalDir", actionDir}}).toJson(QJsonDocument::Compact).toStdString();
    auto defaultStore = kernel.mount(runtime, defaultConfig).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue(); });
    CHECK(QFile::exists(QDir(actionDir).filePath("reminders/schedules.json")));
    auto defaultStop = defaultStore.stop();
    wait([&] { return defaultStop.isReady(); });
    const auto brokenConfig = QJsonDocument(QJsonObject{{"journalDir", actionDir}, {"reminderDir", "relative"}})
        .toJson(QJsonDocument::Compact).toStdString();
    auto damaged = kernel.mount(runtime, brokenConfig).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue(); });
    CHECK(registry.find<ReminderPort>({reminderKey}).value().withService([&](ReminderPort& service) {
        failure(service.list(a), Code::ConfigIo);
    }).hasValue());
    CHECK(registry.find<HarnessPort>({harnessKey}).hasValue() && workflows().hasValue());
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        CHECK(singleWorkflow(service, a).lastAcknowledgedAtUtcMs == due && singleWorkflow(service, b).cancelled);
    }).hasValue());
    auto damagedStop = damaged.stop();
    wait([&] { return damagedStop.isReady(); });
    CHECK(damagedStop.tryResult()->value().quiescent);

    const auto aliasConfig = QJsonDocument(QJsonObject{{"journalDir", actionDir}, {"reminderDir", scheduledDir}})
        .toJson(QJsonDocument::Compact).toStdString();
    auto alias = kernel.mount(runtime, aliasConfig).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue() && workflows().hasValue(); });
    CHECK(registry.find<ReminderPort>({reminderKey}).value().withService([&](ReminderPort& service) {
        failure(service.list(a), Code::ConfigIo);
    }).hasValue());
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        CHECK(singleWorkflow(service, a).lastAcknowledgedAtUtcMs == due);
    }).hasValue());
    auto aliasStop = alias.stop();
    wait([&] { return aliasStop.isReady(); });
    CHECK(aliasStop.tryResult()->value().quiescent);

    const auto invalidActionDir = dir.filePath("invalid-workflow");
    CHECK(QDir().mkpath(invalidActionDir));
    write(QDir(invalidActionDir).filePath("workflow-schedules"), QByteArrayLiteral("not a directory"));
    const auto invalidWorkflowConfig = QJsonDocument(QJsonObject{{"journalDir", invalidActionDir}})
        .toJson(QJsonDocument::Compact).toStdString();
    auto invalidWorkflow = kernel.mount(runtime, invalidWorkflowConfig).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue() && workflows().hasValue(); });
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        failure(service.list(a), Code::ConfigIo);
    }).hasValue());
    CHECK(registry.find<ReminderPort>({reminderKey}).value().withService([&](ReminderPort& service) {
        CHECK(service.list(a).hasValue());
    }).hasValue());
    CHECK(registry.find<HarnessPort>({harnessKey}).hasValue());
    auto invalidWorkflowStop = invalidWorkflow.stop();
    wait([&] { return invalidWorkflowStop.isReady(); });
    CHECK(invalidWorkflowStop.tryResult()->value().quiescent);

    const auto invalidRecurringDir = dir.filePath("invalid-recurring");
    CHECK(QDir().mkpath(invalidRecurringDir));
    write(QDir(invalidRecurringDir).filePath("workflow-recurring-schedules"), QByteArrayLiteral("not a directory"));
    const auto invalidRecurringConfig = QJsonDocument(QJsonObject{{"journalDir", invalidRecurringDir}})
        .toJson(QJsonDocument::Compact).toStdString();
    auto badRecurring = kernel.mount(runtime, invalidRecurringConfig).value();
    wait([&] { return registry.find<ReminderPort>({reminderKey}).hasValue() && workflows().hasValue() && recurring().hasValue(); });
    CHECK(recurring().value().withService([&](ScheduledWorkflowCalendarPort& service) {
        failure(service.list(a), Code::ConfigIo);
    }).hasValue());
    CHECK(workflows().value().withService([&](ScheduledWorkflowPort& service) {
        CHECK(service.list(a).hasValue());
    }).hasValue());
    CHECK(registry.find<ReminderPort>({reminderKey}).value().withService([&](ReminderPort& service) {
        CHECK(service.list(a).hasValue());
    }).hasValue());
    CHECK(registry.find<HarnessPort>({harnessKey}).hasValue());
    auto closed = kernel.close();
    wait([&] { return closed.isReady(); });
    CHECK(closed.tryResult()->value().quiescent && scheduler->close().hasValue());
}
}
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { timing(); capacity(); management(); recovery(); mountedTimer(); }
    catch (const std::exception& e) { qCritical() << e.what(); return 1; }
    return 0;
}
