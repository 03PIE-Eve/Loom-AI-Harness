#include "service.hpp"
#include "action_journal.hpp"
#include "reminders.hpp"
#include "workspace_search.hpp"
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
struct SearchRoute {
    using AuthorizationPort = Authorization;
    using FilesPort = Files;
    using ReceiptType = Receipt;
    Action action;
    ServiceRef<Authorization> source;
    ServiceRef<Files> files;
    std::shared_ptr<Matches> matches = std::make_shared<Matches>();
};

using LiteralRoute = SearchRoute<WorkspaceSearchAction, WorkspaceSearchAuthorizationPort, WorkspaceSearchPort,
                                 WorkspaceMatches, WorkspaceSearchReceipt>;
using PatternRoute = SearchRoute<WorkspaceQueryAction, WorkspaceQueryAuthorizationPort, WorkspaceQueryPort,
                                 WorkspaceQueryResult, WorkspaceQueryReceipt>;

struct SearchExecution {
    std::variant<LiteralRoute, PatternRoute> route;
    WorkspaceSearchTicket ticket;
    QString directory;
};

template<typename Authorization, typename Files>
struct SearchBinding {
    ServiceRef<Authorization> source;
    ServiceRef<Files> files;
    CancellationToken cancellation;
    QString generation = QUuid::createUuid().toString(QUuid::WithoutBraces);
};

using LiteralBinding = SearchBinding<WorkspaceSearchAuthorizationPort, WorkspaceSearchPort>;
using PatternBinding = SearchBinding<WorkspaceQueryAuthorizationPort, WorkspaceQueryPort>;

struct Pending {
    ToolAction action;
    Material material;
    QString ticket;
    std::optional<ServiceRef<MaterialSourcePort>> source;
    std::optional<SearchExecution> search;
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

class Harness final : public HarnessPort, public ActionReceiptPort, public WorkspaceSearchToolPort {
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
        for (const auto& p : active_.values()) if (!p->search) p->stop.requestCancel();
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
        cancelSearch<LiteralRoute>();
    }

    void attachQuery(ServiceRef<WorkspaceQueryAuthorizationPort> source, ServiceRef<WorkspaceQueryPort> files,
                     CancellationToken binding)
    {
        queryBinding_.emplace(PatternBinding{std::move(source), std::move(files), std::move(binding)});
    }

    void detachQuery()
    {
        queryBinding_.reset();
        cancelSearch<PatternRoute>();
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
        return executeSearch<LiteralRoute>(std::move(action), searchBinding_, workspaceSearchToolName,
            QStringLiteral("允许本轮在所选工作区内查找文字？"), std::move(cancel), std::move(update), std::move(output));
    }

    Operation execute(WorkspaceQueryAction action, CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output)
    {
        const auto kind = action.query.kind;
        return executeSearch<PatternRoute>(std::move(action), queryBinding_, workspaceQueryToolName(kind),
            kind == WorkspaceQueryKind::Glob ? QStringLiteral("允许本轮在所选工作区内按通配符查找文件？")
                                             : QStringLiteral("允许本轮在所选工作区内按正则表达式查找文字？"),
            std::move(cancel), std::move(update), std::move(output));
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
                             allow ? "Tool generation unavailable" : (p->search ? "Workspace search denied" : "Material read denied")));
            return !allow;
        }
        try {
            p->enteringTool = true;
            // If this checkpoint cannot be committed, no snapshot is retrieved.
            p->approved = true;
            save(key, *p, "dispatching");
            if (p->search) {
                auto operation = dispatchSearch(*p);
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
    static QString searchJournalKey(const QString& runId) { return action_journal::key(runId, QString{}); }

    template<typename Binding>
    bool bindingAvailable(const std::optional<Binding>& binding) const
    {
        return binding && !binding->cancellation.isCancellationRequested() && !lifetime_.isCancellationRequested();
    }

    template<typename Route>
    void cancelSearch()
    {
        for (const auto& p : active_.values()) {
            if (p->search && std::holds_alternative<Route>(p->search->route)) p->stop.requestCancel();
        }
        poll();
    }

    template<typename Route, typename Action, typename Binding>
    Operation executeSearch(Action action, const std::optional<Binding>& binding, QString name, QString approvalLabel,
                            CancellationToken cancel, Update update, std::shared_ptr<ToolReply> output)
    {
        if (!output || !update || !workspace_search::validAction(action))
            return fail(ErrorCode::InvalidArgument, "Invalid workspace search action");
        if (cancel.isCancellationRequested()) return fail(ErrorCode::OperationCancelled, "Run cancelled");
        if (!bindingAvailable(binding) || binding->generation != action.generation)
            return fail(ErrorCode::ServiceRetiring, "Workspace search generation unavailable");
        const auto key = action_journal::key(action.runId, action.actionId);
        const auto receipt = searchJournalKey(action.runId);
        if (active_.contains(key) || !action_journal::vacant(dir_, receipt))
            return fail(ErrorCode::ConfigConflict, "Workspace search already recorded for Run");

        auto p = std::make_shared<Pending>();
        p->action = {action.runId, action.actionId, std::move(name), action.generation, {}};
        p->caller = cancel;
        p->binding = binding->cancellation;
        p->notify = std::move(update);
        p->output = std::move(output);
        p->search.emplace(SearchExecution{Route{std::move(action), binding->source, binding->files}, {}, {}});
        auto& route = std::get<Route>(p->search->route);
        std::optional<Result<WorkspaceSearchTicket>> prepared;
        const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
            prepared.emplace(source.prepare(route.action));
        });
        if (!access.hasValue()) return failedTask(access.error());
        if (!prepared->hasValue()) return failedTask(prepared->error());
        p->search->ticket = prepared->value();
        const auto& ticket = p->search->ticket;
        if (ticket.id.isEmpty() || !workspace_search::validDigest(ticket.scopeSha256) || cancel.isCancellationRequested() ||
            !available(*p) || !action_journal::vacant(dir_, receipt) || active_.contains(key)) {
            discard(*p);
            return fail(ErrorCode::OperationCancelled, "Prepared workspace search expired");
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

    static Result<Operation> dispatchSearch(Pending& p)
    {
        auto& search = *p.search;
        return std::visit([&](auto& route) -> Result<Operation> {
            using Route = std::decay_t<decltype(route)>;
            std::optional<Result<WorkspaceSearchScope>> checked;
            const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
                checked.emplace(source.checkout(route.action, search.ticket.id));
            });
            if (!access.hasValue()) return Result<Operation>::failure(access.error());
            if (!checked->hasValue()) return Result<Operation>::failure(checked->error());
            auto scope = checked->value();
            if (scope.workspaceId.isEmpty() || !QDir::isAbsolutePath(scope.root.path) || scope.root.identity.isEmpty() ||
                !workspace_search::validDirectory(scope.relativeDirectory) ||
                workspaceSearchScopeDigest(scope) != search.ticket.scopeSha256)
                return Result<Operation>::failure(makeError(ErrorCode::InvalidArgument, "Workspace search scope changed after approval"));
            p.checkedOut = true;
            search.directory = scope.relativeDirectory;
            auto operation = route.files.invoke([scope = std::move(scope), query = route.action.query, output = route.matches,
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
        }, search.route);
    }

    static void discard(Pending& p)
    {
        if (p.search) {
            auto& search = *p.search;
            if (search.ticket.id.isEmpty()) return;
            const auto ticket = std::exchange(search.ticket.id, {});
            std::visit([&](auto& route) {
                using Authorization = typename std::decay_t<decltype(route)>::AuthorizationPort;
                route.source.withService([&](Authorization& source) { source.discard(route.action, ticket); });
            }, search.route);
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
        if (!p.search) return available(p.action);
        if (std::holds_alternative<PatternRoute>(p.search->route))
            return bindingAvailable(queryBinding_) && queryBinding_->generation == p.action.generation;
        return bindingAvailable(searchBinding_) && searchBinding_->generation == p.action.generation;
    }

    void save(const QString& key, const Pending& p, const QString& status) const
    {
        QJsonObject document{{"run", p.action.runId}, {"action", p.action.actionId}, {"name", p.action.name},
                             {"generation", p.action.generation}, {"status", status},
                             {"harnessApproved", p.approved}, {"ownerCheckout", p.checkedOut}};
        if (p.search) {
            document.insert("scopeSha256", QString::fromLatin1(p.search->ticket.scopeSha256));
            std::visit([&](const auto& route) {
                document.insert("wireCallId", route.action.wireCallId);
                if constexpr (std::is_same_v<std::decay_t<decltype(route)>, PatternRoute>)
                    document.insert("querySha256", QString::fromLatin1(workspace_search::queryDigest(route.action.query)));
            }, p.search->route);
        } else {
            document.insert("materialId", p.material.id);
            document.insert("snapshotSha256", QString::fromLatin1(p.material.sha256));
            if (status == "completed") document.insert("references", QJsonArray::fromStringList(p.toolOutput->references));
        }
        if (status == "completed")
            document.insert("resultSha256", QString::fromLatin1(hash(p.toolOutput->text.toUtf8())));
        const auto bytes = QJsonDocument(document).toJson(QJsonDocument::Compact);
        if (bytes.size() > action_journal::maxReceiptBytes)
            throw std::runtime_error("Harness action metadata exceeds the journal limit");
        QSaveFile file(action_journal::path(dir_, p.search ? searchJournalKey(p.action.runId) : key));
        file.setDirectWriteFallback(false);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
            throw std::runtime_error("Cannot commit Harness action journal");
    }

    void finish(const QString& key, const std::shared_ptr<Pending>& p, const QString& status,
                std::optional<ErrorInfo> error = {})
    {
        active_.remove(key);
        if (!p->search) discard(*p);
        try {
            save(key, *p, status);
            auto publishedStatus = status;
            if (!error && p->search) {
                auto& search = *p->search;
                const auto cancelled = [&] {
                    return p->caller.isCancellationRequested() || p->binding.isCancellationRequested() ||
                           p->stop.token().isCancellationRequested() || lifetime_.isCancellationRequested();
                };
                if (!cancelled()) {
                    error = std::visit([&](auto& route) -> std::optional<ErrorInfo> {
                        using Route = std::decay_t<decltype(route)>;
                        using Receipt = typename Route::ReceiptType;
                        const Receipt receipt{route.action, search.ticket.scopeSha256, hash(p->toolOutput->text.toUtf8())};
                        std::optional<Result<void>> accepted;
                        const auto access = route.source.withService([&](typename Route::AuthorizationPort& source) {
                            accepted.emplace(source.complete(receipt, search.ticket.id, *route.matches));
                        });
                        if (!access.hasValue()) return access.error();
                        if (!accepted->hasValue()) return accepted->error();
                        return {};
                    }, search.route);
                }
                if (!error && cancelled())
                    error = makeError(ErrorCode::OperationCancelled, "Workspace search retired during delivery");
                if (error) {
                    publishedStatus = "failed";
                    save(key, *p, publishedStatus);
                }
            }
            p->notify({p->action.actionId + '/' + publishedStatus, "tool_" + publishedStatus,
                       p->action.name + " · " + publishedStatus});
            if (!error) *p->output = *p->toolOutput;
        } catch (const std::exception& e) {
            error = makeError(ErrorCode::CallbackFailed, e.what());
        }
        if (p->search) discard(*p);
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
            const auto cancelReason = p->search ? "Workspace search cancelled" : "Read cancelled";
            if (p->enteringTool) continue;
            if (!p->invocation) {
                if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, cancelReason));
                continue;
            }
            const auto result = p->invocation->tryResult();
            if (!result) continue;
            if (cancelled) finish(key, p, "cancelled", makeError(ErrorCode::OperationCancelled, cancelReason));
            else if (!result->hasValue()) finish(key, p, "failed", result->error());
            else if (p->search) {
                try {
                    auto& search = *p->search;
                    p->toolOutput->text = std::visit([&](auto& route) {
                        *route.matches = workspace_search::project(*route.matches, search.directory, route.action.query);
                        if constexpr (std::is_same_v<std::decay_t<decltype(route)>, LiteralRoute>)
                            return QString::fromUtf8(workspaceSearchToolBody(*route.matches));
                        else
                            return QString::fromUtf8(workspaceQueryToolBody(route.action.query.kind, *route.matches));
                    }, search.route);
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
    std::optional<PatternBinding> queryBinding_;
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
            auto cleanup = setup.addCleanup([service] {
                service->detach();
                service->detachSearch();
                service->detachQuery();
                return completedTask();
            });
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
    return queryAttached.hasValue() ? completedTask() : failedTask(queryAttached.error());
}
