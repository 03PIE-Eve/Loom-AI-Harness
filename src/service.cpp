#include "service.hpp"
#include "action_journal.hpp"
#include "reminders.hpp"
#include <loom_ai/material_source.hpp>
#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QHash>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUuid>
#include <optional>
#include <stdexcept>

namespace {
using namespace plugin_runtime;
using namespace loom_ai::ports;
using Operation = plugin_runtime::Task<void>;

QByteArray hash(const QByteArray& bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

Operation fail(ErrorCode code, const char* message)
{
    return failedTask(makeError(code, message));
}

QString journalDirectory(const std::string& config)
{
    const auto raw = QByteArray::fromStdString(config).trimmed();
    if (!raw.isEmpty()) {
        const auto doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) throw std::runtime_error("Harness configuration must be a JSON object");
        if (doc.object().contains("journalDir")) {
            const auto path = doc.object().value("journalDir").toString();
            if (!QDir::isAbsolutePath(path)) throw std::runtime_error("journalDir must be absolute");
            return path;
        }
    }
    const auto local = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (local.isEmpty()) throw std::runtime_error("Application data location is unavailable");
    return QDir(local).filePath(QStringLiteral("loom-ai-harness"));
}

struct Pending {
    ToolAction action;
    Material material;
    QString ticket;
    std::optional<ServiceRef<MaterialSourcePort>> source;
    CancellationToken caller;
    CancellationToken binding;
    CancellationSource stop;
    Update notify;
    std::shared_ptr<ToolReply> output;
    std::shared_ptr<ToolReply> toolOutput = std::make_shared<ToolReply>();
    Promise<void> done;
    std::optional<Operation> invocation;
    bool decided = false;
    bool approved = false;
    bool checkedOut = false;
    bool enteringTool = false;
};

class Harness final : public HarnessPort, public ActionReceiptPort {
public:
    explicit Harness(const QString& directory) : dir_(directory), writer_(dir_.filePath("writer.lock"))
    {
        if (!dir_.mkpath(".")) throw std::runtime_error("Cannot create Harness journal directory");
        writer_.setStaleLockTime(0);
        if (!writer_.tryLock(0)) throw std::runtime_error("Cannot acquire Harness journal lock");
        // Runtime cancellation tokens can be queried from any thread. A local
        // timer only runs while calls exist and settles them on the owner.
        timer_.setInterval(20);
        QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { poll(); });
    }

    void publish(CancellationToken lifetime) { lifetime_ = std::move(lifetime); }
    ActionReceipt lookup(const QString& runId, const QString& actionId) const override
    {
        return action_journal::lookup(dir_, runId, actionId);
    }

    void attach(ServiceRef<MaterialToolPort> tool, ServiceRef<MaterialSourcePort> source, CancellationToken binding)
    {
        tool_ = std::move(tool);
        source_ = std::move(source);
        binding_ = std::move(binding);
        bindingId_ = QUuid::createUuid().toString(QUuid::WithoutBraces) + '/';
    }
    void detach()
    {
        tool_.reset();
        source_.reset();
        for (const auto& p : active_.values()) p->stop.requestCancel();
        poll();
    }

    QVector<ToolDescription> tools() const override
    {
        if (!tool_ || !source_ || lifetime_.isCancellationRequested() || binding_.isCancellationRequested()) return {};
        ToolDescription description;
        const auto available = tool_->withService([&](MaterialToolPort& reader) { description = reader.describe(); });
        if (!available.hasValue() || description.generation.isEmpty() || description.name != "read_material") return {};
        description.generation.prepend(bindingId_);
        return {description};
    }

    Operation execute(const RunInput& input, ToolAction action, Update update, std::shared_ptr<ToolReply> output) override
    {
        if (!output || !update || input.runId.isEmpty() || input.runId != action.runId || action.actionId.isEmpty())
            return fail(ErrorCode::InvalidArgument, "Invalid run, action or callback");
        if (input.cancel.isCancellationRequested()) return fail(ErrorCode::OperationCancelled, "Run cancelled");
        if (!available(action)) return fail(ErrorCode::ServiceRetiring, "Tool generation unavailable");
        const auto id = action.arguments.value("materialId").toString();
        if (action.arguments.size() != 1 || id.isEmpty() || input.materialIds.count(id) != 1)
            return fail(ErrorCode::InvalidArgument, "Material is outside the approved inputs");
        const Material* found = nullptr;
        for (const auto& snapshot : input.snapshots) {
            if (!snapshot.bytes.isEmpty()) return fail(ErrorCode::InvalidArgument, "Run must carry metadata only");
            if (snapshot.id != id) continue;
            if (found) return fail(ErrorCode::InvalidArgument, "Conflicting material metadata");
            found = &snapshot;
        }
        if (!found) return fail(ErrorCode::InvalidArgument, "Material snapshot unavailable");

        const auto key = action_journal::key(input.runId, action.actionId);
        if (active_.contains(key) || lookup(input.runId, action.actionId).status != ActionReceiptStatus::Absent)
            return fail(ErrorCode::ConfigConflict, "Action already recorded; inspect its prior outcome");
        auto p = std::make_shared<Pending>();
        p->action = std::move(action);
        p->material = *found;
        p->source = source_;
        p->caller = input.cancel;
        p->binding = binding_;
        p->notify = std::move(update);
        p->output = std::move(output);
        std::optional<Result<QString>> prepared;
        const auto access = p->source->withService([&](MaterialSourcePort& source) {
            prepared.emplace(source.prepare(p->action.runId, p->action.actionId, p->material));
        });
        if (!access.hasValue()) return failedTask(access.error());
        if (!prepared->hasValue()) return failedTask(prepared->error());
        p->ticket = prepared->value();
        if (p->ticket.isEmpty() || p->binding.isCancellationRequested() || p->caller.isCancellationRequested()) {
            discard(*p);
            return fail(ErrorCode::OperationCancelled, "Prepared material scope expired");
        }
        try {
            save(key, *p, "awaiting");
            active_.insert(key, p);
            timer_.start();
            p->notify({p->action.actionId, "approval_requested",
                       QStringLiteral("允许只读访问 %1（%2）？").arg(p->material.name, p->material.id)});
        } catch (const std::exception& error) {
            // An observer may synchronously answer before it throws. An actual
            // invocation must drain before the public promise can settle.
            p->stop.requestCancel();
            if (!p->invocation) {
                active_.remove(key);
                discard(*p);
                p->done.reject(makeError(ErrorCode::CallbackFailed, error.what()));
            }
        }
        return p->done.task();
    }

    bool answer(const QString& run, const QString& id, bool allow) override
    {
        const auto key = action_journal::key(run, id);
        const auto p = active_.value(key);
        if (!p || p->decided || p->stop.token().isCancellationRequested() || p->caller.isCancellationRequested()) return false;
        p->decided = true;
        if (!allow || !available(p->action)) {
            finish(key, p, allow ? "unavailable" : "denied",
                   makeError(allow ? ErrorCode::ServiceRetiring : ErrorCode::OperationCancelled,
                             allow ? "Tool generation unavailable" : "Material read denied"));
            return !allow;
        }
        try {
            const auto ref = *tool_;
            p->enteringTool = true;
            // If this checkpoint cannot be committed, no snapshot is retrieved.
            p->approved = true;
            save(key, *p, "dispatching");
            std::optional<Result<Material>> checked;
            const auto access = p->source->withService([&](MaterialSourcePort& source) {
                checked.emplace(source.checkout(run, id, p->ticket));
            });
            if (!access.hasValue() || !checked->hasValue()) {
                p->enteringTool = false;
                finish(key, p, "unavailable", access.hasValue() ? checked->error() : access.error());
                return false;
            }
            const auto material = checked->value();
            p->checkedOut = true;
            if (material.id != p->material.id || material.name != p->material.name ||
                material.sha256 != p->material.sha256 || hash(material.bytes) != p->material.sha256) {
                p->enteringTool = false;
                finish(key, p, "failed", makeError(ErrorCode::InvalidArgument, "Material source returned another snapshot"));
                return false;
            }
            p->invocation.emplace(ref.invoke([p, material, bindingId = bindingId_](MaterialToolPort& reader) {
                if (p->caller.isCancellationRequested() || p->stop.token().isCancellationRequested())
                    return fail(ErrorCode::OperationCancelled, "Run cancelled");
                const auto description = reader.describe();
                if (description.name != p->action.name || bindingId + description.generation != p->action.generation)
                    return fail(ErrorCode::ServiceRetiring, "Tool generation changed");
                return reader.read(material, p->stop.token(), p->toolOutput);
            }));
            p->enteringTool = false;
        } catch (const std::exception& error) {
            p->enteringTool = false;
            finish(key, p, "failed", makeError(ErrorCode::ConfigIo, error.what()));
            return true;
        }
        poll();
        return true;
    }

private:
    static void discard(Pending& p)
    {
        if (!p.source || p.ticket.isEmpty()) return;
        p.source->withService([&](MaterialSourcePort& source) {
            source.discard(p.action.runId, p.action.actionId, p.ticket);
        });
        p.ticket.clear();
    }

    bool available(const ToolAction& action) const
    {
        const auto catalog = tools();
        return !catalog.isEmpty() && catalog.front().name == action.name && catalog.front().generation == action.generation;
    }

    void save(const QString& key, const Pending& p, const QString& status) const
    {
        QJsonObject document{{"run", p.action.runId}, {"action", p.action.actionId}, {"name", p.action.name},
                             {"generation", p.action.generation}, {"materialId", p.material.id},
                             {"snapshotSha256", QString::fromLatin1(p.material.sha256)}, {"status", status},
                             {"harnessApproved", p.approved}, {"ownerCheckout", p.checkedOut}};
        if (status == "completed") {
            document.insert("resultSha256", QString::fromLatin1(hash(p.toolOutput->text.toUtf8())));
            document.insert("references", QJsonArray::fromStringList(p.toolOutput->references));
        }
        const auto bytes = QJsonDocument(document).toJson(QJsonDocument::Compact);
        if (bytes.size() > action_journal::maxReceiptBytes)
            throw std::runtime_error("Harness action metadata exceeds the journal limit");
        QSaveFile file(action_journal::path(dir_, key));
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            throw std::runtime_error("Cannot commit Harness action journal");
    }

    void finish(const QString& key, const std::shared_ptr<Pending>& p, const QString& status,
                std::optional<ErrorInfo> error = {})
    {
        active_.remove(key);
        discard(*p);
        try {
            save(key, *p, status);
            p->notify({p->action.actionId + '/' + status, "tool_" + status, p->action.name + " · " + status});
            if (!error) *p->output = *p->toolOutput;
        } catch (const std::exception& e) {
            error = makeError(ErrorCode::CallbackFailed, e.what());
        }
        if (error) p->done.reject(std::move(*error));
        else p->done.resolve();
    }

    void poll()
    {
        // Snapshot the keys because a synchronous notification may submit or
        // cancel another action before it returns.
        for (const auto& key : active_.keys()) {
            const auto p = active_.value(key);
            if (!p) continue;
            if (p->caller.isCancellationRequested() || p->binding.isCancellationRequested()
                || lifetime_.isCancellationRequested()) p->stop.requestCancel();
            const bool cancelled = p->stop.token().isCancellationRequested();
            if (p->enteringTool) continue;
            if (!p->invocation) {
                if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, "Read cancelled"));
                continue;
            }
            const auto result = p->invocation->tryResult();
            if (!result) continue;
            if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, "Read cancelled"));
            else if (!result->hasValue()) finish(key, p, "failed", result->error());
            else if (p->toolOutput->references != QStringList{p->material.id})
                finish(key, p, "failed", makeError(ErrorCode::InvalidArgument, "Tool returned an unexpected reference"));
            else finish(key, p, "completed");
        }
        if (active_.isEmpty()) timer_.stop();
    }

    QDir dir_;
    QLockFile writer_;
    QTimer timer_;
    CancellationToken lifetime_, binding_;
    QString bindingId_;
    std::optional<ServiceRef<MaterialToolPort>> tool_;
    std::optional<ServiceRef<MaterialSourcePort>> source_;
    QHash<QString, std::shared_ptr<Pending>> active_;
};
} // namespace

plugin_runtime::Task<void> activateHarness(plugin_runtime::Context root)
{
    using namespace plugin_runtime;
    using namespace loom_ai::ports;
    std::shared_ptr<Harness> service;
    try { service = std::make_shared<Harness>(journalDirectory(root.config())); }
    catch (const std::exception& e) { return failedTask(makeError(ErrorCode::ConfigIo, e.what())); }
    Runtime publisher([service](Context ctx) {
        auto lifetime = ctx.effect([service](EffectSetupContext setup) {
            service->publish(setup.cancellation());
            auto cleanup = setup.addCleanup([service] { service->detach(); return completedTask(); });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "harness lifetime");
        if (!lifetime.hasValue()) return failedTask(lifetime.error());
        auto publication = ctx.provide<HarnessPort>({harnessKey}, service);
        if (!publication.hasValue()) return failedTask(publication.error());
        auto receipts = ctx.provide<ActionReceiptPort>({actionReceiptsKey}, service);
        return receipts.hasValue() ? lifetime.value().ready() : failedTask(receipts.error());
    }, {}, {ServiceOutput::of<HarnessPort>({harnessKey}), ServiceOutput::of<ActionReceiptPort>({actionReceiptsKey})});
    auto published = root.inject(publisher);
    if (!published.hasValue()) return failedTask(published.error());
    Runtime reminders([](Context ctx) {
        const auto config = QJsonDocument::fromJson(QByteArray::fromStdString(ctx.config())).object();
        const auto directory = config.contains("reminderDir") ? config.value("reminderDir").toString() :
            QDir(journalDirectory(ctx.config())).filePath(QStringLiteral("reminders"));
        auto reminders = std::make_shared<Reminders>(directory, [] { return QDateTime::currentMSecsSinceEpoch(); });
        auto lifetime = ctx.effect([reminders](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([reminders] { reminders->retire(); return completedTask(); });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "reminder lifetime");
        if (!lifetime.hasValue()) return failedTask(lifetime.error());
        auto port = ctx.provide<ReminderPort>({reminderKey}, reminders);
        if (!port.hasValue()) return failedTask(port.error());
        auto calendar = ctx.provide<ReminderCalendarPort>({reminderCalendarKey}, reminders);
        return calendar.hasValue() ? lifetime.value().ready() : failedTask(calendar.error());
    }, {}, {ServiceOutput::of<ReminderPort>({reminderKey}), ServiceOutput::of<ReminderCalendarPort>({reminderCalendarKey})});
    auto scheduled = root.inject(reminders, root.config());
    if (!scheduled.hasValue()) return failedTask(scheduled.error());
    Runtime connection([service](Context ctx) {
        auto tool = ctx.consume<MaterialToolPort>({materialsKey});
        if (!tool.hasValue()) return failedTask(tool.error());
        auto source = ctx.consume<MaterialSourcePort>({materialSourceKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto attached = ctx.effect([service, ref = tool.value(), sourceRef = source.value()](EffectSetupContext setup) {
            service->attach(ref, sourceRef, setup.cancellation());
            auto cleanup = setup.addCleanup([service] { service->detach(); return completedTask(); });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "material binding");
        return attached.hasValue() ? attached.value().ready() : failedTask(attached.error());
    }, {ServiceRequirement::of<MaterialToolPort>({materialsKey}), ServiceRequirement::of<MaterialSourcePort>({materialSourceKey})});
    auto attached = root.inject(connection);
    return attached.hasValue() ? completedTask() : failedTask(attached.error());
}
