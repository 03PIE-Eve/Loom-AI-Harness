#pragma once
#include <loom_ai/reminder_management.hpp>
#include <functional>
#include <memory>

class Reminders final : public loom_ai::ports::ReminderPort, public loom_ai::ports::ReminderCalendarPort,
                        public loom_ai::ports::ReminderManagementPort {
public:
    enum class StoreKind { Reminders, WorkflowSchedules, RecurringWorkflowSchedules };
    static constexpr qint64 maxSnapshotBytes = 32 * 1024 * 1024;
    static QByteArray storeVersion(StoreKind);
    static bool validSnapshot(const QByteArray&);
    explicit Reminders(QString directory, std::function<qint64()> clock, StoreKind kind = StoreKind::Reminders);
    ~Reminders();
    void retire();
    plugin_runtime::Result<void> create(loom_ai::ports::ReminderDefinition) override;
    plugin_runtime::Result<void> createCalendar(loom_ai::ports::ReminderDefinition, loom_ai::ports::ReminderCalendarRule) override;
    plugin_runtime::Result<QVector<loom_ai::ports::ReminderCalendarEntry>> listCalendar(const QString& scope) override;
    plugin_runtime::Result<QVector<loom_ai::ports::ReminderEntry>> list(const QString& scope) override;
    plugin_runtime::Result<void> cancel(const QString& scope, const QString& id) override;
    plugin_runtime::Result<void> update(const loom_ai::ports::ReminderCalendarEntry&, loom_ai::ports::ReminderEdit) override;
    plugin_runtime::Result<void> cancel(const loom_ai::ports::ReminderCalendarEntry&) override;
    plugin_runtime::Result<void> acknowledge(const QString& scope, const QString& id, qint64 occurrenceAtUtcMs) override;

private:
    plugin_runtime::Result<void> add(loom_ai::ports::ReminderDefinition, std::optional<loom_ai::ports::ReminderCalendarRule>);
    struct State;
    std::unique_ptr<State> state_;
};
