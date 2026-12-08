#pragma once
#include <loom_ai/reminders.hpp>
#include <functional>
#include <memory>

class Reminders final : public loom_ai::ports::ReminderPort {
public:
    explicit Reminders(QString directory, std::function<qint64()> clock);
    ~Reminders();
    void retire();
    plugin_runtime::Result<void> create(loom_ai::ports::ReminderDefinition) override;
    plugin_runtime::Result<QVector<loom_ai::ports::ReminderEntry>> list(const QString& scope) override;
    plugin_runtime::Result<void> cancel(const QString& scope, const QString& id) override;
    plugin_runtime::Result<void> acknowledge(const QString& scope, const QString& id, qint64 occurrenceAtUtcMs) override;

private:
    struct State;
    std::unique_ptr<State> state_;
};
