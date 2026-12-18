/** @file service.cpp
 * @brief 管理 Harness 的动作日志、审批和各自独立退役的工具子实例。
 */
#include "service.hpp"
#include "action_journal.hpp"
#include "platform_runs.hpp"
#include "recurring_workflows.hpp"
#include "reminders.hpp"
#include "workspace_search.hpp"
#include "workspace_search_artifact.hpp"
#include <plugin_runtime/composition.hpp>
#include <loom_ai/material_source.hpp>
#include <loom_ai/scheduled_workflow.hpp>
#include <loom_ai/workspace_search_retention.hpp>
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
#include <type_traits>
#include <utility>
#include <variant>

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

template<typename Action, typename Authorization, typename Files, typename Matches, typename Receipt>
struct WorkspaceRoute {
    using AuthorizationPort = Authorization;
    using FilesPort = Files;
    using ReceiptType = Receipt;
    Action action;
    ServiceRef<Authorization> source;
    ServiceRef<Files> files;
    std::shared_ptr<Matches> result = std::make_shared<Matches>();
};

using LiteralRoute = WorkspaceRoute<WorkspaceSearchAction, WorkspaceSearchAuthorizationPort, WorkspaceSearchPort,
                                 WorkspaceMatches, WorkspaceSearchReceipt>;
using PatternRoute = WorkspaceRoute<WorkspaceQueryAction, WorkspaceQueryAuthorizationPort, WorkspaceQueryPort,
                                 WorkspaceQueryResult, WorkspaceQueryReceipt>;

using ReadRoute = WorkspaceRoute<WorkspaceReadAction, WorkspaceReadAuthorizationPort, WorkspaceFilesPort,
                                 WorkspaceText, WorkspaceReadReceipt>;

struct ReadArtifactBinding {
    ServiceRef<WorkspaceReadArtifactAuthorizationPort> source;
    CancellationToken cancellation;
};

struct SearchRetentionBinding {
    ServiceRef<WorkspaceSearchRetentionPort> source;
    CancellationToken cancellation;
};

struct WorkspaceExecution {
    std::variant<LiteralRoute, PatternRoute, ReadRoute> route;
    QString ticket;
    QByteArray approvalSha256;
    QString directory;
    std::optional<WorkspaceReadSelection> selection;
    QByteArray artifactBody;
    std::optional<ReadArtifactBinding> readArtifactOwner;
    std::shared_ptr<const SearchRetentionBinding> retention;
};

template<typename Authorization, typename Files>
struct WorkspaceBinding {
    ServiceRef<Authorization> source;
    ServiceRef<Files> files;
    CancellationToken cancellation;
    QString generation = QUuid::createUuid().toString(QUuid::WithoutBraces);
};

using LiteralBinding = WorkspaceBinding<WorkspaceSearchAuthorizationPort, WorkspaceSearchPort>;
using PatternBinding = WorkspaceBinding<WorkspaceQueryAuthorizationPort, WorkspaceQueryPort>;
using ReadBinding = WorkspaceBinding<WorkspaceReadAuthorizationPort, WorkspaceFilesPort>;

struct Pending {
    ToolAction action;
    Material material;
    QString ticket;
    std::optional<ServiceRef<MaterialSourcePort>> source;
    std::optional<WorkspaceExecution> workspace;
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

class Harness final : public HarnessPort, public ActionReceiptPort, public WorkspaceSearchToolPort,
                      public WorkspaceSearchArtifactPort, public WorkspaceReadArtifactPort {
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

    /** @brief 子实例通过本所有者访问同一写锁保护的日志。 */
    const QDir& journal() const { return dir_; }
    void publish(CancellationToken lifetime) { lifetime_ = std::move(lifetime); }
    ActionReceipt lookup(const QString& runId, const QString& actionId) const override
    {
        return action_journal::lookup(dir_, runId, actionId);
    }
    Result<WorkspaceSearchArtifact> open(const WorkspaceSearchArtifactKey& key) override
    {
        return workspace_search_artifact::open(dir_, key);
    }

    Result<WorkspaceReadArtifact> open(const WorkspaceReadArtifactKey& key) override
    {
        if (!validWorkspaceReadArtifactKey(key))
            return Result<WorkspaceReadArtifact>::failure(makeError(ErrorCode::InvalidArgument, "Invalid workspace read artifact"));
        if (!bindingAvailable(readArtifactBinding_))
            return Result<WorkspaceReadArtifact>::failure(makeError(ErrorCode::DependencyMissing, "Workspace read artifact authorization is unavailable"));
        const auto binding = *readArtifactBinding_;
        std::optional<Result<void>> approved;
        const auto access = binding.source.withService([&](WorkspaceReadArtifactAuthorizationPort& source) {
            approved.emplace(source.authorizeOpen(key));
        });
        if (!access.hasValue()) return Result<WorkspaceReadArtifact>::failure(access.error());
        if (!approved->hasValue()) return Result<WorkspaceReadArtifact>::failure(approved->error());
        const auto retired = [&] { return binding.cancellation.isCancellationRequested() || lifetime_.isCancellationRequested(); };
        if (retired())
            return Result<WorkspaceReadArtifact>::failure(makeError(ErrorCode::OperationCancelled, "Workspace read artifact authorization retired"));
        if (!action_journal::matchesReadArtifact(dir_, key))
            return Result<WorkspaceReadArtifact>::failure(makeError(ErrorCode::InvalidArgument, "Workspace read artifact does not match a completed action"));
        auto artifact = workspace_search_artifact::open(dir_, key);
        if (retired())
            return Result<WorkspaceReadArtifact>::failure(makeError(ErrorCode::OperationCancelled, "Workspace read artifact authorization retired"));
        return artifact;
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
        for (const auto& p : active_.values()) if (!p->workspace) p->stop.requestCancel();
        poll();
    }

    void attachSearch(ServiceRef<WorkspaceSearchAuthorizationPort> source, ServiceRef<WorkspaceSearchPort> files,
                      CancellationToken binding)
    {
        searchBinding_.emplace(LiteralBinding{std::move(source), std::move(files), std::move(binding)});
    }

    void detachSearch()
    {
        searchBinding_.reset();
        cancelWorkspace<LiteralRoute>();
    }

    void attachRetention(ServiceRef<WorkspaceSearchRetentionPort> source, CancellationToken binding)
    {
        retention_ = std::make_shared<SearchRetentionBinding>(SearchRetentionBinding{std::move(source), std::move(binding)});
    }

    void detachRetention() { retention_.reset(); }

    void attachQuery(ServiceRef<WorkspaceQueryAuthorizationPort> source, ServiceRef<WorkspaceQueryPort> files,
                     CancellationToken binding)
    {
        queryBinding_.emplace(PatternBinding{std::move(source), std::move(files), std::move(binding)});
    }

    void detachQuery()
    {
        queryBinding_.reset();
        cancelWorkspace<PatternRoute>();
    }

    void attachRead(ServiceRef<WorkspaceReadAuthorizationPort> source, ServiceRef<WorkspaceFilesPort> files,
                    CancellationToken binding)
    {
        readBinding_.emplace(ReadBinding{std::move(source), std::move(files), std::move(binding)});
    }

    void detachRead()
    {
        readBinding_.reset();
        cancelWorkspace<ReadRoute>();
    }

    void attachReadArtifacts(ServiceRef<WorkspaceReadArtifactAuthorizationPort> source, CancellationToken binding)
    {
        readArtifactBinding_.emplace(ReadArtifactBinding{std::move(source), std::move(binding)});
    }

    void detachReadArtifacts()
    {
        readArtifactBinding_.reset();
        for (const auto& p : active_.values())
            if (p->workspace && p->workspace->readArtifactOwner) p->stop.requestCancel();
        poll();
    }

    ToolDescription describeRead() const
    {
        return bindingAvailable(readBinding_) ? workspaceReadToolDescription(readBinding_->generation) : ToolDescription{};
    }

    ToolDescription describe() const override
    {
        if (!bindingAvailable(searchBinding_)) return {};
        const QJsonObject query{{"type", "string"}, {"description", "One single-line literal text query"}};
        const QJsonObject parameters{{"type", "object"}, {"additionalProperties", false},
                                     {"properties", QJsonObject{{"query", query}}}, {"required", QJsonArray{"query"}}};
        return {workspaceSearchToolName, searchBinding_->generation, {{"name", workspaceSearchToolName},
            {"description", "Find literal text in the workspace directory authorized for this turn. This requires user approval."},
            {"parameters", parameters}}};
    }

    QVector<ToolDescription> queryTools() const
    {
        if (!bindingAvailable(queryBinding_)) return {};
        return {workspaceQueryToolDescription(WorkspaceQueryKind::Glob, queryBinding_->generation),
                workspaceQueryToolDescription(WorkspaceQueryKind::Regex, queryBinding_->generation)};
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
        return announce(key, p, QStringLiteral("允许只读访问 %1（%2）？").arg(p->material.name, p->material.id));
    }

    Operation execute(WorkspaceSearchAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output) override
    {
        return executeWorkspace<LiteralRoute>(std::move(action), searchBinding_, workspaceSearchToolName,
            QStringLiteral("允许本轮在所选工作区内查找文字？"), std::move(cancel), std::move(update), std::move(output));
    }

    Operation execute(WorkspaceQueryAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output)
    {
        const auto kind = action.query.kind;
        return executeWorkspace<PatternRoute>(std::move(action), queryBinding_, workspaceQueryToolName(kind),
            kind == WorkspaceQueryKind::Glob ? QStringLiteral("允许本轮在所选工作区内按通配符查找文件？")
                                             : QStringLiteral("允许本轮在所选工作区内按正则表达式查找文字？"),
            std::move(cancel), std::move(update), std::move(output));
    }

    Operation execute(WorkspaceReadAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output)
    {
        return executeWorkspace<ReadRoute>(std::move(action), readBinding_, workspaceReadToolName,
            QStringLiteral("允许本轮读取已发现文件的有界节录？"), std::move(cancel), std::move(update), std::move(output));
    }

    bool answer(const QString& run, const QString& id, bool allow) override
    {
        const auto key = action_journal::key(run, id);
        const auto p = active_.value(key);
        if (!p || p->decided || p->stop.token().isCancellationRequested() || p->caller.isCancellationRequested()) return false;
        p->decided = true;
        if (!allow || !available(*p)) {
            finish(key, p, allow ? "unavailable" : "denied",
                   makeError(allow ? ErrorCode::ServiceRetiring : ErrorCode::OperationCancelled,
                             allow ? "Tool generation unavailable" : (p->workspace ? "Workspace action denied" : "Material read denied")));
            return !allow;
        }
        try {
            p->enteringTool = true;
            // If this checkpoint cannot be committed, no snapshot is retrieved.
            p->approved = true;
            save(key, *p, "dispatching");
            if (p->workspace) {
                auto operation = dispatchWorkspace(*p);
                p->enteringTool = false;
                if (!operation.hasValue()) {
                    finish(key, p, "unavailable", operation.error());
                    return false;
                }
                p->invocation.emplace(operation.value());
                poll();
                return true;
            }
            const auto ref = *tool_;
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
    template<typename Route>
    static QString workspaceJournalKey(const QString& runId)
    {
        if constexpr (std::is_same_v<Route, ReadRoute>) return action_journal::workspaceReadKey(runId);
        return action_journal::key(runId, QString{});
    }

    template<typename Binding>
    bool bindingAvailable(const std::optional<Binding>& binding) const
    {
        return binding && !binding->cancellation.isCancellationRequested() && !lifetime_.isCancellationRequested();
    }

    template<typename Route>
    void cancelWorkspace()
    {
        for (const auto& p : active_.values()) {
            if (p->workspace && std::holds_alternative<Route>(p->workspace->route)) p->stop.requestCancel();
        }
        poll();
    }

    template<typename Route, typename Action, typename Binding>
    Operation executeWorkspace(Action action, const std::optional<Binding>& binding, QString name, QString approvalLabel,
                               CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output)
    {
        if (!output || !update || !workspace_search::validAction(action))
            return fail(ErrorCode::InvalidArgument, "Invalid workspace action");
        if (cancel.isCancellationRequested()) return fail(ErrorCode::OperationCancelled, "Run cancelled");
        if (!bindingAvailable(binding) || binding->generation != action.generation)
            return fail(ErrorCode::ServiceRetiring, "Workspace tool generation unavailable");
        const auto key = action_journal::key(action.runId, action.actionId);
        const auto receipt = workspaceJournalKey<Route>(action.runId);
        if (active_.contains(key) || !action_journal::vacant(dir_, receipt))
            return fail(ErrorCode::ConfigConflict, "Workspace action already recorded for Run");

        auto p = std::make_shared<Pending>();
        p->action = {action.runId, action.actionId, std::move(name), action.generation, {}};
        p->caller = cancel;
        p->binding = binding->cancellation;
        p->notify = std::move(update);
        p->output = std::move(output);
        p->workspace.emplace(WorkspaceExecution{Route{std::move(action), binding->source, binding->files}});
        if constexpr (std::is_same_v<Route, LiteralRoute>)
            p->workspace->retention = retention_;
        if constexpr (std::is_same_v<Route, ReadRoute>)
            if (bindingAvailable(readArtifactBinding_)) p->workspace->readArtifactOwner = readArtifactBinding_;
        auto& route = std::get<Route>(p->workspace->route);
        using Ticket = std::conditional_t<std::is_same_v<Route, ReadRoute>, WorkspaceReadTicket, WorkspaceSearchTicket>;
        std::optional<Result<Ticket>> prepared;
        const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
            prepared.emplace(source.prepare(route.action));
        });
        if (!access.hasValue()) return failedTask(access.error());
        if (!prepared->hasValue()) return failedTask(prepared->error());
        const auto& ticket = prepared->value();
        p->workspace->ticket = ticket.id;
        if constexpr (std::is_same_v<Route, ReadRoute>) p->workspace->approvalSha256 = ticket.selectionSha256;
        else p->workspace->approvalSha256 = ticket.scopeSha256;
        if (ticket.id.isEmpty() || !workspace_search::validDigest(p->workspace->approvalSha256) || cancel.isCancellationRequested() ||
            !available(*p) || !action_journal::vacant(dir_, receipt) || active_.contains(key)) {
            discard(*p);
            return fail(ErrorCode::OperationCancelled, "Prepared workspace action expired");
        }
        return announce(key, p, std::move(approvalLabel));
    }

    Operation announce(const QString& key, const std::shared_ptr<Pending>& p, QString label)
    {
        try {
            save(key, *p, "awaiting");
            active_.insert(key, p);
            timer_.start();
            p->notify({p->action.actionId, "approval_requested", std::move(label)});
        } catch (const std::exception& error) {
            // A synchronous decision can already have started an invocation.
            p->stop.requestCancel();
            if (!p->invocation) {
                active_.remove(key);
                discard(*p);
                p->done.reject(makeError(ErrorCode::CallbackFailed, error.what()));
            }
        }
        return p->done.task();
    }

    static Result<Operation> dispatchWorkspace(Pending& p)
    {
        auto& workspace = *p.workspace;
        return std::visit([&](auto& route) -> Result<Operation> {
            using Route = std::decay_t<decltype(route)>;
            using Scope = std::conditional_t<std::is_same_v<Route, ReadRoute>, WorkspaceReadSelection, WorkspaceSearchScope>;
            std::optional<Result<Scope>> checked;
            const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
                checked.emplace(source.checkout(route.action, workspace.ticket));
            });
            if (!access.hasValue()) return Result<Operation>::failure(access.error());
            if (!checked->hasValue()) return Result<Operation>::failure(checked->error());
            auto scope = checked->value();
            if constexpr (std::is_same_v<Route, ReadRoute>) {
                if (!workspace_search::validSelection(route.action, scope) ||
                    workspaceReadSelectionDigest(scope) != workspace.approvalSha256)
                    return Result<Operation>::failure(makeError(ErrorCode::InvalidArgument, "Workspace file changed after approval"));
                p.checkedOut = true;
                workspace.selection = scope;
                CancellationToken artifactLifetime;
                if (workspace.readArtifactOwner) {
                    artifactLifetime = workspace.readArtifactOwner->cancellation;
                    const WorkspaceReadTicket ticket{workspace.ticket, workspace.approvalSha256};
                    std::optional<Result<bool>> retain;
                    const auto approved = workspace.readArtifactOwner->source.withService([&](WorkspaceReadArtifactAuthorizationPort& source) {
                        retain.emplace(source.retain(route.action, ticket, scope));
                    });
                    if (!approved.hasValue()) return Result<Operation>::failure(approved.error());
                    if (!retain->hasValue()) return Result<Operation>::failure(retain->error());
                    if (artifactLifetime.isCancellationRequested())
                        return Result<Operation>::failure(makeError(ErrorCode::OperationCancelled, "Workspace read artifact authorization retired"));
                    if (!retain->value()) {
                        workspace.readArtifactOwner.reset();
                        artifactLifetime = {};
                    }
                }
                auto operation = route.files.invoke([selection = std::move(scope), output = route.result, caller = p.caller,
                                                      stop = p.stop.token(), binding = p.binding, artifactLifetime](WorkspaceFilesPort& files) mutable {
                    if (caller.isCancellationRequested() || stop.isCancellationRequested() || binding.isCancellationRequested() ||
                        artifactLifetime.isCancellationRequested())
                        return fail(ErrorCode::OperationCancelled, "Workspace read cancelled");
                    return files.readText(std::move(selection.scope.root), std::move(selection.relativeFile),
                                          std::move(selection.expectedSha256), stop, std::move(output));
                });
                return Result<Operation>::success(std::move(operation));
            } else {
                if (!workspace_search::validScope(scope) || workspaceSearchScopeDigest(scope) != workspace.approvalSha256)
                    return Result<Operation>::failure(makeError(ErrorCode::InvalidArgument, "Workspace search scope changed after approval"));
                p.checkedOut = true;
                workspace.directory = scope.relativeDirectory;
                auto operation = route.files.invoke([scope = std::move(scope), query = route.action.query, output = route.result,
                                                      caller = p.caller, stop = p.stop.token(),
                                                      binding = p.binding](typename Route::FilesPort& files) mutable {
                    if (caller.isCancellationRequested() || stop.isCancellationRequested() || binding.isCancellationRequested())
                        return fail(ErrorCode::OperationCancelled, "Workspace search cancelled");
                    if constexpr (std::is_same_v<Route, LiteralRoute>) {
                        return files.search(std::move(scope.root), std::move(scope.relativeDirectory), std::move(query),
                                            stop, std::move(output));
                    } else {
                        return files.query(std::move(scope.root), std::move(scope.relativeDirectory), std::move(query),
                                           stop, std::move(output));
                    }
                });
                return Result<Operation>::success(std::move(operation));
            }
        }, workspace.route);
    }

    static void discard(Pending& p)
    {
        if (p.workspace) {
            auto& workspace = *p.workspace;
            if (workspace.ticket.isEmpty()) return;
            const auto ticket = std::exchange(workspace.ticket, {});
            std::visit([&](auto& route) {
                using Authorization = typename std::decay_t<decltype(route)>::AuthorizationPort;
                route.source.withService([&](Authorization& source) { source.discard(route.action, ticket); });
            }, workspace.route);
            return;
        }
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

    bool available(const Pending& p) const
    {
        if (!p.workspace) return available(p.action);
        if (std::holds_alternative<ReadRoute>(p.workspace->route))
            return bindingAvailable(readBinding_) && readBinding_->generation == p.action.generation &&
                !readArtifactRetired(p);
        if (std::holds_alternative<PatternRoute>(p.workspace->route))
            return bindingAvailable(queryBinding_) && queryBinding_->generation == p.action.generation;
        return bindingAvailable(searchBinding_) && searchBinding_->generation == p.action.generation;
    }

    static bool readArtifactRetired(const Pending& p)
    {
        return p.workspace && p.workspace->readArtifactOwner &&
            p.workspace->readArtifactOwner->cancellation.isCancellationRequested();
    }

    bool cancelled(const Pending& p) const
    {
        return p.caller.isCancellationRequested() || p.binding.isCancellationRequested() ||
            p.stop.token().isCancellationRequested() || readArtifactRetired(p) || lifetime_.isCancellationRequested();
    }

    void save(const QString& key, const Pending& p, const QString& status, const WorkspaceReadArtifactKey* artifact = nullptr) const
    {
        QJsonObject document{{"run", p.action.runId}, {"action", p.action.actionId}, {"name", p.action.name},
                             {"generation", p.action.generation}, {"status", status},
                             {"harnessApproved", p.approved}, {"ownerCheckout", p.checkedOut}};
        auto journalKey = key;
        if (p.workspace) {
            std::visit([&](const auto& route) {
                using Route = std::decay_t<decltype(route)>;
                journalKey = workspaceJournalKey<Route>(p.action.runId);
                document.insert("wireCallId", route.action.wireCallId);
                if constexpr (std::is_same_v<Route, ReadRoute>) {
                    document.insert("selectionSha256", QString::fromLatin1(p.workspace->approvalSha256));
                    if (status == "completed") document.insert("fileSha256", QString::fromLatin1(route.result->sha256));
                } else {
                    document.insert("scopeSha256", QString::fromLatin1(p.workspace->approvalSha256));
                    if constexpr (std::is_same_v<Route, PatternRoute>)
                        document.insert("querySha256", QString::fromLatin1(workspace_search::queryDigest(route.action.query)));
                }
            }, p.workspace->route);
        } else {
            document.insert("materialId", p.material.id);
            document.insert("snapshotSha256", QString::fromLatin1(p.material.sha256));
            if (status == "completed") document.insert("references", QJsonArray::fromStringList(p.toolOutput->references));
        }
        if (status == "completed") {
            document.insert("resultSha256", QString::fromLatin1(hash(p.toolOutput->text.toUtf8())));
            if (artifact) {
                document.insert("artifactId", QString::fromLatin1(artifact->id));
                document.insert("artifactWorkspace", artifact->workspaceId);
            }
        }
        const auto bytes = QJsonDocument(document).toJson(QJsonDocument::Compact);
        if (bytes.size() > action_journal::maxReceiptBytes)
            throw std::runtime_error("Harness action metadata exceeds the journal limit");
        QSaveFile file(action_journal::path(dir_, journalKey));
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            throw std::runtime_error("Cannot commit Harness action journal");
    }

    std::optional<ErrorInfo> publishReadArtifact(const QString& key, const Pending& p, const QByteArray& projectionSha256,
                                                 std::optional<WorkspaceReadArtifactKey>& staged)
    {
        const auto& workspace = *p.workspace;
        const auto* route = std::get_if<ReadRoute>(&workspace.route);
        if (!route || !workspace.readArtifactOwner || route->result->utf8.size() <= maxWorkspaceToolResultBytes) return {};

        WorkspaceReadArtifactKey artifact{{}, workspace.selection->scope.workspaceId, p.action.runId, p.action.actionId,
                                          workspace.approvalSha256, projectionSha256, route->result->sha256};
        artifact.id = workspaceReadArtifactId(workspace.ticket, artifact);
        if (!workspace_search_artifact::save(dir_, artifact, route->result->utf8))
            return makeError(ErrorCode::ConfigIo, "Cannot save the retained workspace read result");
        staged = std::move(artifact);
        if (cancelled(p)) return makeError(ErrorCode::OperationCancelled, "Workspace read artifact authorization retired");
        save(key, p, "completed", &*staged);

        std::optional<Result<void>> accepted;
        const WorkspaceReadReceipt receipt{route->action, staged->selectionSha256, staged->fileSha256, staged->projectionSha256};
        const auto access = workspace.readArtifactOwner->source.withService([&](WorkspaceReadArtifactAuthorizationPort& source) {
            accepted.emplace(source.publish(receipt, workspace.ticket, *staged));
        });
        if (!access.hasValue()) return access.error();
        if (!accepted->hasValue()) return accepted->error();
        if (cancelled(p)) return makeError(ErrorCode::OperationCancelled, "Workspace read artifact authorization retired");
        return {};
    }

    bool allowSearchArtifact(const Pending& pending, const WorkspaceSearchArtifactKey& key) const
    {
        const auto& workspace = *pending.workspace;
        if (std::holds_alternative<PatternRoute>(workspace.route)) return true;
        // A replacement owner cannot grant retention for an earlier action.
        // Losing this optional capability does not revoke the bounded reply.
        const auto& owner = workspace.retention;
        const auto current = [&] {
            return owner && owner == retention_ && !owner->cancellation.isCancellationRequested() && !cancelled(pending);
        };
        if (!current() || !validWorkspaceSearchArtifactKey(key)) return false;
        bool allowed = false;
        const auto access = owner->source.withService([&](WorkspaceSearchRetentionPort& service) {
            allowed = service.allowExtendedMatches(key);
        });
        return access.hasValue() && allowed && current();
    }

    void finish(const QString& key, const std::shared_ptr<Pending>& p, const QString& status,
                std::optional<ErrorInfo> error = {})
    {
        active_.remove(key);
        if (!p->workspace) discard(*p);
        std::optional<WorkspaceReadArtifactKey> stagedReadArtifact;
        try {
            save(key, *p, status);
            auto publishedStatus = status;
            if (!error && p->workspace) {
                auto& workspace = *p->workspace;
                const auto resultSha256 = hash(p->toolOutput->text.toUtf8());
                if (!cancelled(*p)) {
                    error = std::visit([&](auto& route) -> std::optional<ErrorInfo> {
                        using Route = std::decay_t<decltype(route)>;
                        using Receipt = typename Route::ReceiptType;
                        std::optional<Result<void>> accepted;
                        const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
                            if constexpr (std::is_same_v<Route, ReadRoute>) {
                                const Receipt receipt{route.action, workspace.approvalSha256, route.result->sha256, resultSha256};
                                accepted.emplace(source.complete(receipt, workspace.ticket, *route.result));
                            } else {
                                const Receipt receipt{route.action, workspace.approvalSha256, resultSha256};
                                accepted.emplace(source.complete(receipt, workspace.ticket, *route.result));
                            }
                        });
                        if (!access.hasValue()) return access.error();
                        if (!accepted->hasValue()) return accepted->error();
                        return {};
                    }, workspace.route);
                }
                if (!error && !cancelled(*p)) error = publishReadArtifact(key, *p, resultSha256, stagedReadArtifact);
                if (!error && cancelled(*p))
                    error = makeError(ErrorCode::OperationCancelled, "Workspace action retired during delivery");
                if (error) {
                    publishedStatus = "failed";
                    save(key, *p, publishedStatus);
                } else if (!workspace.artifactBody.isEmpty()) {
                    WorkspaceSearchArtifactKey artifact{{}, p->action.runId, p->action.actionId, workspace.approvalSha256,
                                                        resultSha256};
                    artifact.id = workspaceSearchArtifactId(workspace.ticket, artifact);
                    if (allowSearchArtifact(*p, artifact))
                        workspace_search_artifact::save(dir_, artifact, workspace.artifactBody);
                }
            }
            p->notify({p->action.actionId + '/' + publishedStatus, "tool_" + publishedStatus,
                       p->action.name + " · " + publishedStatus});
            if (!error) *p->output = *p->toolOutput;
        } catch (const std::exception& e) {
            error = makeError(ErrorCode::CallbackFailed, e.what());
        }
        if (error && stagedReadArtifact) {
            workspace_search_artifact::discard(dir_, *stagedReadArtifact);
            try { save(key, *p, "failed"); } catch (const std::exception&) {}
        }
        if (p->workspace) discard(*p);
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
            if (cancelled(*p)) p->stop.requestCancel();
            const bool cancelled = p->stop.token().isCancellationRequested();
            const auto cancelReason = p->workspace ? "Workspace action cancelled" : "Read cancelled";
            if (p->enteringTool) continue;
            if (!p->invocation) {
                if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, cancelReason));
                continue;
            }
            const auto result = p->invocation->tryResult();
            if (!result) continue;
            if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, cancelReason));
            else if (!result->hasValue()) finish(key, p, "failed", result->error());
            else if (p->workspace) {
                try {
                    auto& workspace = *p->workspace;
                    p->toolOutput->text = std::visit([&](auto& route) {
                        using Route = std::decay_t<decltype(route)>;
                        if constexpr (std::is_same_v<Route, ReadRoute>) {
                            const auto body = workspaceReadToolBody(*workspace.selection, *route.result);
                            if (!body) throw std::invalid_argument("Workspace read result did not match the authorized snapshot");
                            return QString::fromUtf8(*body);
                        } else {
                            auto projected = workspace_search::project(*route.result, workspace.directory, route.action.query);
                            if constexpr (std::is_same_v<Route, LiteralRoute>) {
                                if (workspace.retention)
                                    workspace.artifactBody = workspace_search_artifact::body(*route.result, projected);
                                *route.result = std::move(projected);
                                return QString::fromUtf8(workspaceSearchToolBody(*route.result));
                            } else {
                                const auto kind = route.action.query.kind;
                                workspace.artifactBody = workspace_search_artifact::body(kind, *route.result, projected);
                                *route.result = std::move(projected);
                                return QString::fromUtf8(workspaceQueryToolBody(kind, *route.result));
                            }
                        }
                    }, workspace.route);
                    finish(key, p, "completed");
                } catch (const std::exception& error) {
                    finish(key, p, "failed", makeError(ErrorCode::AbiProtocol, error.what()));
                }
            }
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
    std::optional<LiteralBinding> searchBinding_;
    std::shared_ptr<const SearchRetentionBinding> retention_;
    std::optional<PatternBinding> queryBinding_;
    std::optional<ReadBinding> readBinding_;
    std::optional<ReadArtifactBinding> readArtifactBinding_;
    QHash<QString, std::shared_ptr<Pending>> active_;
};

class PatternTools final : public WorkspaceQueryToolPort {
public:
    explicit PatternTools(std::shared_ptr<Harness> service) : service_(std::move(service)) {}

    QVector<ToolDescription> tools() const override { return service_->queryTools(); }

    Operation execute(WorkspaceQueryAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output) override
    {
        return service_->execute(std::move(action), std::move(cancel), std::move(update), std::move(output));
    }

    bool answer(const QString& run, const QString& id, bool allow) override { return service_->answer(run, id, allow); }

private:
    std::shared_ptr<Harness> service_;
};

class ReadTools final : public WorkspaceReadToolPort {
public:
    explicit ReadTools(std::shared_ptr<Harness> service) : service_(std::move(service)) {}
    ToolDescription describe() const override { return service_->describeRead(); }
    Operation execute(WorkspaceReadAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output) override
    {
        return service_->execute(std::move(action), std::move(cancel), std::move(update), std::move(output));
    }
    bool answer(const QString& run, const QString& id, bool allow) override { return service_->answer(run, id, allow); }

private:
    std::shared_ptr<Harness> service_;
};

class ScheduledWorkflows final : public ScheduledWorkflowPort {
public:
    explicit ScheduledWorkflows(QString directory)
        : reminders_(std::move(directory), [] { return QDateTime::currentMSecsSinceEpoch(); },
                     Reminders::StoreKind::WorkflowSchedules) {}

    void retire() { reminders_.retire(); }

    Result<void> create(ScheduledWorkflowDefinition definition) override
    {
        return reminders_.create({std::move(definition.scope), std::move(definition.id), std::move(definition.conversationId),
                                  label, label, definition.dueAtUtcMs, 0});
    }

    Result<QVector<ScheduledWorkflowEntry>> list(const QString& scope) override
    {
        using Entries = Result<QVector<ScheduledWorkflowEntry>>;
        const auto snapshot = reminders_.listCalendar(scope);
        if (!snapshot.hasValue()) return Entries::failure(snapshot.error());
        QVector<ScheduledWorkflowEntry> entries;
        entries.reserve(snapshot.value().size());
        for (const auto& item : snapshot.value()) {
            const auto& row = item.entry;
            const auto& definition = row.definition;
            if (item.calendar || definition.intervalMs || definition.title != label || definition.prompt != label)
                return Entries::failure(makeError(ErrorCode::ConfigIo, "Invalid scheduled workflow store entry"));
            entries.append({{definition.id, definition.scope, definition.conversationId, definition.firstAtUtcMs},
                            row.pendingAtUtcMs, row.lastAcknowledgedAtUtcMs, row.cancelled});
        }
        return Entries::success(std::move(entries));
    }

    Result<void> cancel(const QString& scope, const QString& id) override
    {
        return reminders_.cancel(scope, id);
    }

    Result<void> acknowledge(const QString& scope, const QString& id, qint64 occurrenceAtUtcMs) override
    {
        return reminders_.acknowledge(scope, id, occurrenceAtUtcMs);
    }

private:
    static constexpr auto label = "loom-ai-scheduled-workflow";
    Reminders reminders_;
};
} // namespace

/** @brief 根实例持有日志写锁，可选桥的撤回只停用依赖它的运行工具。 */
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
            auto cleanup = setup.addCleanup([service] {
                service->detach();
                service->detachSearch();
                service->detachQuery();
                service->detachRead();
                service->detachReadArtifacts();
                return completedTask();
            });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "harness lifetime");
        if (!lifetime.hasValue()) return failedTask(lifetime.error());
        auto publication = ctx.provide<HarnessPort>({harnessKey}, service);
        if (!publication.hasValue()) return failedTask(publication.error());
        auto receipts = ctx.provide<ActionReceiptPort>({actionReceiptsKey}, service);
        if (!receipts.hasValue()) return failedTask(receipts.error());
        auto artifacts = ctx.provide<WorkspaceSearchArtifactPort>({workspaceSearchArtifactKey}, service);
        if (!artifacts.hasValue()) return failedTask(artifacts.error());
        auto retainedReads = ctx.provide<WorkspaceReadArtifactPort>({workspaceReadArtifactKey}, service);
        return retainedReads.hasValue() ? lifetime.value().ready() : failedTask(retainedReads.error());
    }, {}, {ServiceOutput::of<HarnessPort>({harnessKey}), ServiceOutput::of<ActionReceiptPort>({actionReceiptsKey}),
            ServiceOutput::of<WorkspaceSearchArtifactPort>({workspaceSearchArtifactKey}),
            ServiceOutput::of<WorkspaceReadArtifactPort>({workspaceReadArtifactKey})});
    auto published = root.inject(publisher);
    if (!published.hasValue()) return failedTask(published.error());
    auto platform = root.inject(definePlugin({ServiceOutput::of<RunToolsPort>({runToolsKey})},
        [service](Context ctx, ServiceRef<PlatformToolsPort> bridge) {
            return activatePlatformRuns(std::move(ctx), service->journal(), std::move(bridge));
        }, ServiceInput<PlatformToolsPort>{{platformToolsKey}}));
    if (!platform.hasValue()) return failedTask(platform.error());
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
        if (!calendar.hasValue()) return failedTask(calendar.error());
        auto management = ctx.provide<ReminderManagementPort>({reminderManagementKey}, reminders);
        return management.hasValue() ? lifetime.value().ready() : failedTask(management.error());
    }, {}, {ServiceOutput::of<ReminderPort>({reminderKey}), ServiceOutput::of<ReminderCalendarPort>({reminderCalendarKey}),
            ServiceOutput::of<ReminderManagementPort>({reminderManagementKey})});
    auto scheduled = root.inject(reminders, root.config());
    if (!scheduled.hasValue()) return failedTask(scheduled.error());
    Runtime workflowSchedules([](Context ctx) {
        const auto directory = QDir(journalDirectory(ctx.config())).filePath(QStringLiteral("workflow-schedules"));
        auto workflows = std::make_shared<ScheduledWorkflows>(directory);
        auto lifetime = ctx.effect([workflows](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([workflows] { workflows->retire(); return completedTask(); });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "workflow schedule lifetime");
        if (!lifetime.hasValue()) return failedTask(lifetime.error());
        auto port = ctx.provide<ScheduledWorkflowPort>({scheduledWorkflowKey}, workflows);
        return port.hasValue() ? lifetime.value().ready() : failedTask(port.error());
    }, {}, {ServiceOutput::of<ScheduledWorkflowPort>({scheduledWorkflowKey})});
    auto workflowScheduled = root.inject(workflowSchedules, root.config());
    if (!workflowScheduled.hasValue()) return failedTask(workflowScheduled.error());
    Runtime recurringWorkflowSchedules([](Context ctx) {
        const auto directory = QDir(journalDirectory(ctx.config())).filePath(QStringLiteral("workflow-recurring-schedules"));
        auto workflows = std::make_shared<RecurringWorkflows>(directory, [] { return QDateTime::currentMSecsSinceEpoch(); });
        auto lifetime = ctx.effect([workflows](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([workflows] { workflows->retire(); return completedTask(); });
            return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
        }, "recurring workflow schedule lifetime");
        if (!lifetime.hasValue()) return failedTask(lifetime.error());
        auto port = ctx.provide<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey}, workflows);
        return port.hasValue() ? lifetime.value().ready() : failedTask(port.error());
    }, {}, {ServiceOutput::of<ScheduledWorkflowCalendarPort>({scheduledWorkflowCalendarKey})});
    auto recurring = root.inject(recurringWorkflowSchedules, root.config());
    if (!recurring.hasValue()) return failedTask(recurring.error());
    // 工具退出时需要用仍存活的所有者上下文撤回未核销的票据。
    Runtime owner([service](Context ctx) {
        auto source = ctx.consume<MaterialSourcePort>({materialSourceKey});
        if (!source.hasValue()) return failedTask(source.error());
        Runtime connection([service, sourceRef = source.value()](Context child) {
            auto tool = child.consume<MaterialToolPort>({materialsKey});
            if (!tool.hasValue()) return failedTask(tool.error());
            auto binding = child.effect([service, ref = tool.value(), sourceRef](EffectSetupContext setup) {
                service->attach(ref, sourceRef, setup.cancellation());
                auto cleanup = setup.addCleanup([service] { service->detach(); return completedTask(); });
                return cleanup.hasValue() ? completedTask() : failedTask(cleanup.error());
            }, "material binding");
            return binding.hasValue() ? binding.value().ready() : failedTask(binding.error());
        }, {ServiceRequirement::of<MaterialToolPort>({materialsKey})});
        const auto child = ctx.inject(connection);
        return child.hasValue() ? completedTask() : failedTask(child.error());
    }, {ServiceRequirement::of<MaterialSourcePort>({materialSourceKey})});
    auto attached = root.inject(owner);
    if (!attached.hasValue()) return failedTask(attached.error());
    Runtime search([service](Context ctx) {
        auto files = ctx.consume<WorkspaceSearchPort>({workspaceSearchKey});
        if (!files.hasValue()) return failedTask(files.error());
        auto source = ctx.consume<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto binding = ctx.effect([service, files = files.value(), source = source.value()](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([service] { service->detachSearch(); return completedTask(); });
            if (!cleanup.hasValue()) return failedTask(cleanup.error());
            service->attachSearch(source, files, setup.cancellation());
            return completedTask();
        }, "workspace search binding");
        if (!binding.hasValue()) return failedTask(binding.error());
        auto tool = ctx.provide<WorkspaceSearchToolPort>({workspaceSearchToolKey}, service);
        return tool.hasValue() ? binding.value().ready() : failedTask(tool.error());
    }, {ServiceRequirement::of<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}),
        ServiceRequirement::of<WorkspaceSearchPort>({workspaceSearchKey})},
       {ServiceOutput::of<WorkspaceSearchToolPort>({workspaceSearchToolKey})});
    auto searchAttached = root.inject(search);
    if (!searchAttached.hasValue()) return failedTask(searchAttached.error());
    Runtime retention([service](Context ctx) {
        auto source = ctx.consume<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto binding = ctx.effect([service, source = source.value()](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([service] { service->detachRetention(); return completedTask(); });
            if (!cleanup.hasValue()) return failedTask(cleanup.error());
            service->attachRetention(source, setup.cancellation());
            return completedTask();
        }, "literal search retention binding");
        return binding.hasValue() ? binding.value().ready() : failedTask(binding.error());
    }, {ServiceRequirement::of<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey})});
    auto retentionAttached = root.inject(retention);
    if (!retentionAttached.hasValue()) return failedTask(retentionAttached.error());
    Runtime query([service](Context ctx) {
        auto files = ctx.consume<WorkspaceQueryPort>({workspaceQueryKey});
        if (!files.hasValue()) return failedTask(files.error());
        auto source = ctx.consume<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto binding = ctx.effect([service, files = files.value(), source = source.value()](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([service] { service->detachQuery(); return completedTask(); });
            if (!cleanup.hasValue()) return failedTask(cleanup.error());
            service->attachQuery(source, files, setup.cancellation());
            return completedTask();
        }, "workspace query binding");
        if (!binding.hasValue()) return failedTask(binding.error());
        auto tool = ctx.provide<WorkspaceQueryToolPort>({workspaceQueryToolKey}, std::make_shared<PatternTools>(service));
        return tool.hasValue() ? binding.value().ready() : failedTask(tool.error());
    }, {ServiceRequirement::of<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey}),
        ServiceRequirement::of<WorkspaceQueryPort>({workspaceQueryKey})},
       {ServiceOutput::of<WorkspaceQueryToolPort>({workspaceQueryToolKey})});
    auto queryAttached = root.inject(query);
    if (!queryAttached.hasValue()) return failedTask(queryAttached.error());
    Runtime read([service](Context ctx) {
        auto files = ctx.consume<WorkspaceFilesPort>({workspaceFilesKey});
        if (!files.hasValue()) return failedTask(files.error());
        auto source = ctx.consume<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto binding = ctx.effect([service, files = files.value(), source = source.value()](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([service] { service->detachRead(); return completedTask(); });
            if (!cleanup.hasValue()) return failedTask(cleanup.error());
            service->attachRead(source, files, setup.cancellation());
            return completedTask();
        }, "workspace read binding");
        if (!binding.hasValue()) return failedTask(binding.error());
        auto tool = ctx.provide<WorkspaceReadToolPort>({workspaceReadToolKey}, std::make_shared<ReadTools>(service));
        return tool.hasValue() ? binding.value().ready() : failedTask(tool.error());
    }, {ServiceRequirement::of<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey}),
        ServiceRequirement::of<WorkspaceFilesPort>({workspaceFilesKey})},
       {ServiceOutput::of<WorkspaceReadToolPort>({workspaceReadToolKey})});
    auto readAttached = root.inject(read);
    if (!readAttached.hasValue()) return failedTask(readAttached.error());
    Runtime readArtifacts([service](Context ctx) {
        auto source = ctx.consume<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey});
        if (!source.hasValue()) return failedTask(source.error());
        auto binding = ctx.effect([service, source = source.value()](EffectSetupContext setup) {
            auto cleanup = setup.addCleanup([service] { service->detachReadArtifacts(); return completedTask(); });
            if (!cleanup.hasValue()) return failedTask(cleanup.error());
            service->attachReadArtifacts(source, setup.cancellation());
            return completedTask();
        }, "workspace read artifact authorization binding");
        return binding.hasValue() ? binding.value().ready() : failedTask(binding.error());
    }, {ServiceRequirement::of<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey})});
    auto artifactsAttached = root.inject(readArtifacts);
    return artifactsAttached.hasValue() ? completedTask() : failedTask(artifactsAttached.error());
}
