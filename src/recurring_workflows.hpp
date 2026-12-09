#pragma once

#include "reminders.hpp"
#include <loom_ai/scheduled_workflow_calendar.hpp>

class RecurringWorkflows final : public loom_ai::ports::ScheduledWorkflowCalendarPort {
public:
    RecurringWorkflows(QString directory, std::function<qint64()> clock);
    void retire();

    plugin_runtime::Result<void> create(loom_ai::ports::RecurringWorkflowDefinition) override;
    plugin_runtime::Result<QVector<loom_ai::ports::RecurringWorkflowEntry>> list(const QString& scope) override;
    plugin_runtime::Result<void> cancel(const QString& scope, const QString& id) override;
    plugin_runtime::Result<void> acknowledge(const QString& scope, const QString& id, qint64 occurrenceAtUtcMs) override;

private:
    Reminders reminders_;
};
