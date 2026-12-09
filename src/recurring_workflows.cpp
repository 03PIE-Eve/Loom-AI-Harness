#include "recurring_workflows.hpp"
#include <utility>

using namespace loom_ai::ports;
namespace pr = plugin_runtime;

namespace {
constexpr auto label = "loom-ai-recurring-workflow";
}

RecurringWorkflows::RecurringWorkflows(QString directory, std::function<qint64()> clock)
    : reminders_(std::move(directory), std::move(clock), Reminders::StoreKind::RecurringWorkflowSchedules) {}

void RecurringWorkflows::retire()
{
    reminders_.retire();
}

pr::Result<void> RecurringWorkflows::create(RecurringWorkflowDefinition definition)
{
    ReminderDefinition timing{std::move(definition.scope), std::move(definition.id), std::move(definition.conversationId),
                              label, label, 0, 0};
    return reminders_.createCalendar(std::move(timing), std::move(definition.rule));
}

pr::Result<QVector<RecurringWorkflowEntry>> RecurringWorkflows::list(const QString& scope)
{
    using Entries = pr::Result<QVector<RecurringWorkflowEntry>>;
    const auto snapshot = reminders_.listCalendar(scope);
    if (!snapshot.hasValue()) return Entries::failure(snapshot.error());
    QVector<RecurringWorkflowEntry> entries;
    entries.reserve(snapshot.value().size());
    for (const auto& item : snapshot.value()) {
        const auto& row = item.entry;
        const auto& definition = row.definition;
        if (!item.calendar || definition.intervalMs || definition.title != label || definition.prompt != label)
            return Entries::failure(pr::makeError(pr::ErrorCode::ConfigIo, "Invalid recurring workflow store entry"));
        entries.append({{definition.id, definition.scope, definition.conversationId, *item.calendar},
                        definition.firstAtUtcMs, row.nextAtUtcMs, row.pendingAtUtcMs, row.lastAcknowledgedAtUtcMs, row.cancelled});
    }
    return Entries::success(std::move(entries));
}

pr::Result<void> RecurringWorkflows::cancel(const QString& scope, const QString& id)
{
    return reminders_.cancel(scope, id);
}

pr::Result<void> RecurringWorkflows::acknowledge(const QString& scope, const QString& id, qint64 occurrenceAtUtcMs)
{
    return reminders_.acknowledge(scope, id, occurrenceAtUtcMs);
}
