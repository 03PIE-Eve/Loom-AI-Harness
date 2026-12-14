#include "action_journal.hpp"
#include "local_data_uninstall.hpp"
#include "service.hpp"
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_search_artifact.hpp>
#include <loom_ai/workspace_search_retention.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace loom_ai::ports;
using namespace plugin_runtime;

void check(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

template<class T> T checked(const Result<T>& result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return result.value();
}

template<class Predicate> void waitFor(Predicate pred)
{
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < 3500) QCoreApplication::processEvents();
    check(pred(), "Timed out waiting for workspace search");
}

template<class T> auto result(const plugin_runtime::Task<T>& task)
{
    waitFor([&] { return task.isReady(); });
    return task.tryResult();
}

WorkspaceSearchArtifactKey artifactKey(const QString& run, const QString& action, const WorkspaceSearchScope& scope,
                                       const QByteArray& projection)
{
    WorkspaceSearchArtifactKey key{{}, run, action, workspaceSearchScopeDigest(scope), workspaceSearchArtifactDigest(projection)};
    key.id = workspaceSearchArtifactId(run, key);
    return key;
}

QString receiptPath(const QDir& journal, const QString& run)
{
    return action_journal::path(journal, action_journal::key(run, {}));
}

QJsonObject readReceipt(const QDir& journal, const QString& run)
{
    QFile file(receiptPath(journal, run));
    check(file.open(QIODevice::ReadOnly), "Cannot open workspace search receipt");
    const auto bytes = file.readAll();
    check(!bytes.contains("private-root") && !bytes.contains("needle") && !bytes.contains("report.txt") &&
          !bytes.contains("pattern-secret") && !bytes.contains("include-secret") && !bytes.contains("file-secret") &&
          !bytes.contains("excerpt-secret"),
          "Search receipt saved a private path, query or match");
    return QJsonDocument::fromJson(bytes).object();
}

class Authorization final : public WorkspaceSearchAuthorizationPort, public WorkspaceSearchRetentionPort {
public:
    explicit Authorization(QDir dir) : journal(std::move(dir)),
        scope{"workspace", {journal.filePath("private-root"), "stable-identity"}, "selected"} {}

    Result<WorkspaceSearchTicket> prepare(const WorkspaceSearchAction& action) override
    {
        if (action.wireCallId != "model-42" || action.query != " needle ")
            return Result<WorkspaceSearchTicket>::failure(makeError(ErrorCode::InvalidArgument, "Unknown model action"));
        return Result<WorkspaceSearchTicket>::success({action.runId, workspaceSearchScopeDigest(scope)});
    }

    Result<WorkspaceSearchScope> checkout(const WorkspaceSearchAction& action, const QString& ticket) override
    {
        ++checkouts;
        const auto record = readReceipt(journal, action.runId);
        check(record.value("status") == "dispatching" && record.value("harnessApproved") == true &&
              record.value("ownerCheckout") == false, "Owner was contacted before the dispatch checkpoint");
        if (ticket != approvedRun || ticket != action.runId)
            return Result<WorkspaceSearchScope>::failure(makeError(ErrorCode::InvalidArgument, "Owner did not grant the search"));
        auto approved = scope;
        if (changedRoot) approved.root.identity = "another-root";
        return Result<WorkspaceSearchScope>::success(std::move(approved));
    }

    Result<void> complete(const WorkspaceSearchReceipt& receipt, const QString& ticket, const WorkspaceMatches& matches) override
    {
        const auto record = readReceipt(journal, receipt.action.runId);
        const auto body = workspaceSearchToolBody(matches);
        const auto digest = QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex();
        check(ticket == approvedRun && record.value("status") == "completed" && record.value("ownerCheckout") == true &&
              record.value("wireCallId") == receipt.action.wireCallId && record.value("action") == receipt.action.actionId &&
              record.value("generation") == receipt.action.generation && receipt.scopeSha256 == workspaceSearchScopeDigest(scope) &&
              record.value("resultSha256").toString().toLatin1() == digest && receipt.resultSha256 == digest,
              "Result did not match the durable authorized receipt");
        if (rejectResult) return Result<void>::failure(makeError(ErrorCode::OperationCancelled, "Scope withdrawn"));
        check(!matches.matches.isEmpty() && matches.matches.size() <= maxWorkspaceToolMatches && matches.truncated &&
              body.size() <= maxWorkspaceToolResultBytes, "Search body escaped the delivery budget");
        readyBody = body;
        accepted = artifactKey(receipt.action.runId, receipt.action.actionId, scope, body);
        ++completed;
        return Result<void>::success();
    }

    bool allowExtendedMatches(const WorkspaceSearchArtifactKey& key) const override
    {
        retentionChecks.append(key.runId);
        if (throwOnRetention) throw std::runtime_error("retention unavailable");
        const auto path = action_journal::path(QDir(journal.filePath("workspace-search-artifacts")),
                                               QString::fromLatin1(key.id));
        return retain && accepted && !QFile::exists(path) && key.id == accepted->id && key.runId == accepted->runId &&
               key.actionId == accepted->actionId && key.scopeSha256 == accepted->scopeSha256 &&
               key.projectionSha256 == accepted->projectionSha256;
    }

    void discard(const WorkspaceSearchAction&, const QString&) override { ++discarded; }

    QDir journal;
    WorkspaceSearchScope scope;
    QString approvedRun;
    mutable QStringList retentionChecks;
    std::optional<WorkspaceSearchArtifactKey> accepted;
    bool retain = true, throwOnRetention = false;
    QByteArray readyBody;
    bool changedRoot = false, rejectResult = false;
    int checkouts = 0, completed = 0, discarded = 0;
};

class Files final : public WorkspaceSearchPort {
public:
    plugin_runtime::Task<void> search(WorkspaceRoot root, QString directory, QString query, CancellationToken stop,
                                      std::shared_ptr<WorkspaceMatches> output) override
    {
        ++calls;
        check(root.path.endsWith("private-root") && root.identity == "stable-identity" && directory == "selected" &&
              query == " needle ", "Files received another directory or query");
        const auto sha = QByteArray(64, 'a');
        const auto excerpt = longExcerpts ? QStringLiteral(" needle ") + QString(232, QChar(0x6c34)) : QStringLiteral(" needle ");
        for (int line = 1; line < 40; ++line) {
            const auto path = outside ? "sibling/report.txt" : "selected/report.txt";
            output->matches.append({path, line, excerpt, sha});
        }
        if (!hold) return completedTask();
        held = Promise<void>{};
        heldStop = stop;
        return held->task();
    }

    int calls = 0;
    bool outside = false, hold = false, longExcerpts = true;
    std::optional<Promise<void>> held;
    CancellationToken heldStop;
};

class QueryAuthorization final : public WorkspaceQueryAuthorizationPort {
public:
    explicit QueryAuthorization(QDir dir) : journal(std::move(dir)),
        scope{"workspace", {journal.filePath("private-root"), "stable-identity"}, "selected"} {}

    Result<WorkspaceSearchTicket> prepare(const WorkspaceQueryAction& action) override
    {
        if (action.wireCallId != "model-pattern")
            return Result<WorkspaceSearchTicket>::failure(makeError(ErrorCode::InvalidArgument, "Unknown pattern action"));
        return Result<WorkspaceSearchTicket>::success({action.runId, workspaceSearchScopeDigest(scope)});
    }

    Result<WorkspaceSearchScope> checkout(const WorkspaceQueryAction& action, const QString& ticket) override
    {
        ++checkouts;
        const auto record = readReceipt(journal, action.runId);
        check(record.value("status") == "dispatching" && record.value("harnessApproved") == true &&
              record.value("ownerCheckout") == false, "Pattern checkout preceded durable approval");
        if (ticket != approvedRun || ticket != action.runId)
            return Result<WorkspaceSearchScope>::failure(makeError(ErrorCode::InvalidArgument, "Owner did not grant the pattern"));
        auto approved = scope;
        if (changedDirectory) approved.relativeDirectory = "sibling";
        return Result<WorkspaceSearchScope>::success(approved);
    }

    Result<void> complete(const WorkspaceQueryReceipt& receipt, const QString& ticket, const WorkspaceQueryResult& output) override
    {
        const auto& action = receipt.action;
        const auto name = workspaceQueryToolName(action.query.kind);
        const auto query = QJsonDocument(QJsonArray{name, action.query.pattern, action.query.include}).toJson(QJsonDocument::Compact);
        const auto record = readReceipt(journal, action.runId);
        const auto digest = [](const QByteArray& bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex(); };
        const auto body = workspaceQueryToolBody(action.query.kind, output);
        check(ticket == approvedRun && record.value("status") == "completed" && record.value("ownerCheckout") == true &&
              record.value("wireCallId") == action.wireCallId && record.value("action") == action.actionId &&
              record.value("generation") == action.generation && record.value("name") == name &&
              record.value("querySha256").toString().toLatin1() == digest(query) &&
              record.value("scopeSha256").toString().toLatin1() == workspaceSearchScopeDigest(scope) &&
              receipt.scopeSha256 == workspaceSearchScopeDigest(scope) && receipt.resultSha256 == digest(body) &&
              record.value("resultSha256").toString().toLatin1() == receipt.resultSha256,
              "Pattern owner did not get a durable receipt for the exact projected result");
        const auto hitCount = action.query.kind == WorkspaceQueryKind::Glob ? output.paths.size() : output.matches.size();
        check(hitCount > 0 && hitCount <= maxWorkspaceToolMatches && output.truncated &&
              body.size() <= maxWorkspaceToolResultBytes, "Pattern budget was exceeded");
        readyBody = body;
        ++completed;
        return Result<void>::success();
    }

    void discard(const WorkspaceQueryAction&, const QString&) override { ++discarded; }

    QDir journal;
    WorkspaceSearchScope scope;
    QString approvedRun;
    QByteArray readyBody;
    bool changedDirectory = false;
    int checkouts = 0, completed = 0, discarded = 0;
};

class QueryFiles final : public WorkspaceQueryPort {
public:
    plugin_runtime::Task<void> query(WorkspaceRoot root, QString directory, WorkspaceQuerySpec query, CancellationToken stop,
                                     std::shared_ptr<WorkspaceQueryResult> output) override
    {
        ++calls;
        check(root.path.endsWith("private-root") && root.identity == "stable-identity" && directory == "selected" &&
              query.pattern == "pattern-secret*", "Files received the wrong pattern or scope");
        const auto path = QStringLiteral("selected/file-secret-%1.txt");
        const auto excerpt = QStringLiteral("excerpt-secret") + QString(220, QChar(0x6c34));
        for (int index = 0; index < 30; ++index) {
            if (query.kind == WorkspaceQueryKind::Glob) {
                check(query.include.isEmpty(), "Glob received a Regex include");
                output->paths.append({path.arg(index), 1735689600123LL + index});
            } else {
                check(query.include == "include-secret*.txt", "Regex lost its include");
                output->matches.append({{path.arg(index), index + 1, excerpt, QByteArray(64, 'a')}, 2, 3});
            }
        }
        if (outside) output->paths.push_back({"selected-more/file-secret", 0});
        if (mixed) output->matches.push_back({{path.arg(30), 31, excerpt, QByteArray(64, 'a')}, 0, 0});
        if (!hold) return completedTask();
        held.emplace();
        heldStop = stop;
        return held->task();
    }

    bool outside = false, mixed = false, hold = false;
    int calls = 0;
    std::optional<Promise<void>> held;
    CancellationToken heldStop;
};

void exercise()
{
    QTemporaryDir journal;
    check(journal.isValid(), "Cannot create workspace search journal");
    const auto config = QJsonDocument(QJsonObject{{"journalDir", journal.path()}}).toJson().toStdString();
    Kernel kernel(std::make_shared<qt::QtScheduler>());
    const auto harnessRuntime = checked(kernel.registerPlugin("harness", activateHarness));
    auto harness = checked(kernel.mount(harnessRuntime, config));
    check(result(harness.whenActiveAfter())->hasValue(), "Harness activation failed");
    const auto artifacts = [&] { return kernel.services().find<WorkspaceSearchArtifactPort>({workspaceSearchArtifactKey}); };
    const auto openArtifact = [&](const WorkspaceSearchArtifactKey& key) {
        std::optional<Result<WorkspaceSearchArtifact>> opened;
        check(checked(artifacts()).withService([&](WorkspaceSearchArtifactPort& port) { opened.emplace(port.open(key)); }).hasValue(),
              "Workspace search artifacts unavailable");
        return std::move(*opened);
    };
    const auto artifactDocument = [&](const WorkspaceSearchArtifactKey& key) {
        const auto artifact = checked(openArtifact(key));
        const auto document = QJsonDocument::fromJson(artifact.body);
        check(artifact.sha256 == workspaceSearchArtifactDigest(artifact.body) &&
              document.isObject() && document.toJson(QJsonDocument::Compact) == artifact.body,
              "Stored results lost their exact digest or UTF-8 representation");
        return document.object();
    };
    const QDir artifactDirectory(QDir(journal.path()).filePath("workspace-search-artifacts"));
    const auto search = [&] { return kernel.services().find<WorkspaceSearchToolPort>({workspaceSearchToolKey}); };
    check(!search().hasValue(), "Harness exposed a search before capability binding");
    auto files = std::make_shared<Files>();
    Runtime filesRuntime([files](Context ctx) {
        auto output = ctx.provide<WorkspaceSearchPort>({workspaceSearchKey}, files);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceSearchPort>({workspaceSearchKey})});
    checked(kernel.registerRuntime("search.files", filesRuntime));
    auto filesBinding = checked(kernel.mount(filesRuntime));
    check(!search().hasValue(), "Files alone exposed model search");
    auto source = std::make_shared<Authorization>(QDir(journal.path()));
    Runtime retentionRuntime([source](Context ctx) {
        auto output = ctx.provide<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey}, source);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceSearchRetentionPort>({workspaceSearchRetentionKey})});
    checked(kernel.registerRuntime("search.retention", retentionRuntime));
    auto retentionBinding = checked(kernel.mount(retentionRuntime));
    Runtime sourceRuntime([source](Context ctx) {
        auto output = ctx.provide<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey}, source);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceSearchAuthorizationPort>({workspaceSearchAuthorizationKey})});
    checked(kernel.registerRuntime("search.owner", sourceRuntime));
    auto sourceBinding = checked(kernel.mount(sourceRuntime));
    waitFor([&] { return search().hasValue(); });
    auto port = checked(search());
    const auto description = [&] {
        ToolDescription tool;
        check(port.withService([&](WorkspaceSearchToolPort& h) { tool = h.describe(); }).hasValue(), "Search unavailable");
        return tool;
    };
    check(description().name == workspaceSearchToolName && description().function.value("parameters").isObject(),
          "Search schema was not published");
    WorkspaceSearchAction action{"granted", "local-1", "model-42", description().generation, " needle "};
    QVector<PublicUpdate> updates;
    auto reply = std::make_shared<ToolReply>();
    const auto submit = [&] {
        *reply = {};
        return port.invoke([&](WorkspaceSearchToolPort& h) {
            return h.execute(action, {}, [&](const PublicUpdate& update) { updates.append(update); }, reply);
        });
    };
    const auto answer = [&](bool allow) {
        bool accepted = false;
        check(port.withService([&](WorkspaceSearchToolPort& h) { accepted = h.answer(action.runId, action.actionId, allow); }).hasValue(),
              "Search approval unavailable");
        return accepted;
    };
    action.wireCallId = "forged";
    check(!result(submit())->hasValue() && files->calls == 0 && updates.isEmpty(), "Forged model call reached approval");
    action.wireCallId = "model-42";
    auto granted = submit();
    check(!granted.isReady() && files->calls == 0 && source->checkouts == 0 && updates.back().kind == "approval_requested" &&
          updates.back().id == action.actionId && readReceipt(source->journal, action.runId).value("status") == "awaiting",
          "Search reached Files before a durable approval wait");
    source->approvedRun = action.runId;
    check(answer(true) && result(granted)->hasValue() && reply->text.toUtf8() == source->readyBody && reply->references.isEmpty() &&
          source->completed == 1 && files->calls == 1, "Authorized search was not delivered exactly once");
    const auto literalArtifact = artifactKey(action.runId, action.actionId, source->scope, source->readyBody);
    const auto literal = artifactDocument(literalArtifact);
    const auto fullMatches = literal.value("hits").toArray();
    check(literal.value("kind") == "literal" && literal.value("truncated") == false &&
          literal.value("skipped_files") == 0 && fullMatches.size() == 39 &&
          fullMatches.last().toObject().value("line") == 39 &&
          fullMatches.last().toObject().value("sha256") == QString(64, 'a') &&
          fullMatches.last().toObject().value("excerpt").toString().size() == 240,
          "Literal artifact did not preserve all verified native hits");
    auto wrongKey = literalArtifact;
    wrongKey.id = "../invalid";
    check(!openArtifact(wrongKey).hasValue(), "Invalid artifact identifier was accepted");
    wrongKey = literalArtifact;
    wrongKey.runId = "another-run";
    check(!openArtifact(wrongKey).hasValue(), "Artifact opened for the wrong Run");
    wrongKey = literalArtifact;
    wrongKey.actionId = "another-action";
    check(!openArtifact(wrongKey).hasValue(), "Artifact opened for the wrong action");
    wrongKey = literalArtifact;
    wrongKey.scopeSha256 = QByteArray(64, 'b');
    check(!openArtifact(wrongKey).hasValue(), "Artifact opened for the wrong workspace scope");
    wrongKey = literalArtifact;
    wrongKey.projectionSha256 = QByteArray(64, 'b');
    check(!openArtifact(wrongKey).hasValue(), "Artifact opened for the wrong model projection");
    action.actionId = "local-2";
    check(!result(submit())->hasValue() && files->calls == 1, "A second action reused the Run's search grant");
    action.runId = "deny";
    auto denied = submit();
    check(answer(false) && !result(denied)->hasValue() && source->checkouts == 1 && files->calls == 1, "Denial dispatched Files");
    action.runId = "owner-bypass";
    auto bypass = submit();
    check(!answer(true) && !result(bypass)->hasValue() && files->calls == 1, "Harness approval replaced owner grant");
    action.runId = "changed-root";
    source->approvedRun = action.runId;
    source->changedRoot = true;
    auto changed = submit();
    check(!answer(true) && !result(changed)->hasValue() && files->calls == 1, "Changed root reached Files");
    source->changedRoot = false;
    action.runId = "journal-failure";
    source->approvedRun = action.runId;
    auto failed = submit();
    const auto path = receiptPath(source->journal, action.runId);
    check(QFile::remove(path) && QDir().mkdir(path), "Cannot simulate checkpoint failure");
    const auto prior = source->checkouts;
    answer(true);
    check(!result(failed)->hasValue() && files->calls == 1 && source->checkouts == prior, "Failed checkpoint dispatched Files");
    check(QDir().rmdir(path), "Cannot remove checkpoint fixture");
    action.runId = "outside";
    source->approvedRun = action.runId;
    files->outside = true;
    auto outside = submit();
    check(answer(true) && !result(outside)->hasValue() && files->calls == 2 && source->completed == 1 && reply->text.isEmpty(),
          "Out-of-directory search result was relayed");
    files->outside = false;
    action.runId = "withdrawn";
    source->approvedRun = action.runId;
    source->rejectResult = true;
    auto withdrawn = submit();
    check(answer(true) && !result(withdrawn)->hasValue() && files->calls == 3 && reply->text.isEmpty() &&
          readReceipt(source->journal, action.runId).value("status") == "failed", "Rejected delivery left a successful receipt");
    source->rejectResult = false;
    action.runId = "retire";
    source->approvedRun = action.runId;
    files->hold = true;
    auto pending = submit();
    check(answer(true) && !pending.isReady() && files->held.has_value(), "Retirement fixture did not hold Files call");
    auto removed = filesBinding.stop();
    waitFor([&] { return files->heldStop.isCancellationRequested(); });
    check(!pending.isReady(), "Search settled before its Files invocation drained");
    files->held->resolve();
    check(!result(pending)->hasValue() && checked(*result(removed)).quiescent && !search().hasValue() &&
          readReceipt(source->journal, action.runId).value("status") == "cancelled", "Provider removal left a search live");
    filesBinding = checked(kernel.mount(filesRuntime));
    waitFor([&] { return search().hasValue(); });
    port = checked(search());
    action.runId = "stale-binding";
    check(!result(submit())->hasValue() && files->calls == 4, "New provider accepted a retired generation");
    action.runId = "match-limit";
    action.generation = description().generation;
    source->approvedRun = action.runId;
    files->hold = false;
    files->longExcerpts = false;
    auto limited = submit();
    check(answer(true) && result(limited)->hasValue() &&
          QJsonDocument::fromJson(reply->text.toUtf8()).object().value("matches").toArray().size() == maxWorkspaceToolMatches,
          "Workspace search result did not respect the match count limit");
    check(kernel.services().find<HarnessPort>({harnessKey}).hasValue(), "Search retirement removed the legacy Harness");
    const auto persisted = artifactDirectory.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
    check(persisted.size() == 2 && std::all_of(persisted.cbegin(), persisted.cend(), [](const QString& name) {
        return name.endsWith(".json");
    }), "Denied, rejected, cancelled or failed searches left an artifact or temporary file");
    check(checked(*result(harness.stop())).quiescent, "Harness did not release the journal");
    check(!artifacts().hasValue(), "Retired Harness exposed its private result service");
    harness = checked(kernel.mount(harnessRuntime, config));
    waitFor([&] { return search().hasValue(); });
    port = checked(search());
    action.runId = "granted";
    action.actionId = "new-local-action";
    action.generation = description().generation;
    check(!result(submit())->hasValue() && files->calls == 5, "Completed Run dispatched a new search after restart");
    check(artifactDocument(literalArtifact) == literal && files->calls == 5,
          "Completed artifact did not reopen after Harness restart without a new search");

    check(source->retentionChecks == QStringList{"granted", "match-limit"},
          "Retention was checked before a completed authorized receipt");
    const auto projectionOnly = [&](const QString& run, bool replaceOwner = false) {
        action.runId = run;
        source->approvedRun = run;
        files->hold = replaceOwner;
        auto task = submit();
        check(answer(true), "Optional retention changed search approval");
        if (replaceOwner) {
            check(!task.isReady() && files->held, "Files did not hold the in-flight search");
            check(checked(*result(retentionBinding.stop())).quiescent, "Retention provider did not retire");
            retentionBinding = checked(kernel.mount(retentionRuntime));
            check(result(retentionBinding.whenActiveAfter())->hasValue(), "Retention provider was not replaced");
            check(!files->heldStop.isCancellationRequested(), "Retention withdrawal cancelled the approved search");
            files->held->resolve();
            files->hold = false;
        }
        check(result(task)->hasValue() && reply->text.toUtf8() == source->readyBody &&
              QJsonDocument::fromJson(reply->text.toUtf8()).object().value("matches").toArray().size() ==
                  maxWorkspaceToolMatches && readReceipt(source->journal, run).value("status") == "completed",
              "Retention failure changed the permitted projection");
        check(!openArtifact(artifactKey(run, action.actionId, source->scope, source->readyBody)).hasValue() &&
              artifactDirectory.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot) == persisted,
              "Unapproved extra matches or temporary files persisted on disk");
    };
    source->retain = false;
    projectionOnly("skill");
    projectionOnly("goal");
    source->retain = true;
    source->throwOnRetention = true;
    projectionOnly("retention-error");
    source->throwOnRetention = false;
    projectionOnly("retention-replaced", true);
    check(checked(*result(retentionBinding.stop())).quiescent, "Optional retention provider did not stop");
    projectionOnly("no-retention-service");
    check(source->retentionChecks == QStringList{"granted", "match-limit", "skill", "goal", "retention-error"} &&
          description().generation == action.generation, "A missing or replacement owner inherited a pending search");

    const auto query = [&] { return kernel.services().find<WorkspaceQueryToolPort>({workspaceQueryToolKey}); };
    check(!query().hasValue(), "Literal providers exposed typed patterns");
    auto queryFiles = std::make_shared<QueryFiles>();
    Runtime queryFilesRuntime([queryFiles](Context ctx) {
        auto output = ctx.provide<WorkspaceQueryPort>({workspaceQueryKey}, queryFiles);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceQueryPort>({workspaceQueryKey})});
    checked(kernel.registerRuntime("query.files", queryFilesRuntime));
    auto queryFilesBinding = checked(kernel.mount(queryFilesRuntime));
    check(!query().hasValue(), "Files alone exposed model queries");

    auto querySource = std::make_shared<QueryAuthorization>(QDir(journal.path()));
    Runtime querySourceRuntime([querySource](Context ctx) {
        auto output = ctx.provide<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey}, querySource);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceQueryAuthorizationPort>({workspaceQueryAuthorizationKey})});
    checked(kernel.registerRuntime("query.owner", querySourceRuntime));
    checked(kernel.mount(querySourceRuntime));
    waitFor([&] { return query().hasValue(); });
    auto queryPort = checked(query());
    const auto queryCatalog = [&] {
        QVector<ToolDescription> catalog;
        check(queryPort.withService([&](WorkspaceQueryToolPort& h) { catalog = h.tools(); }).hasValue(), "Patterns unavailable");
        check(catalog.size() == 2 && catalog[0].name == workspaceGlobToolName && catalog[1].name == workspaceRegexToolName &&
              !catalog[0].generation.isEmpty() && catalog[0].generation == catalog[1].generation, "Wrong workspace pattern catalog");
        return catalog;
    };
    WorkspaceQueryAction pattern{"granted", "pattern-local", "model-pattern", queryCatalog()[0].generation,
                                 {WorkspaceQueryKind::Glob, "pattern-secret*", {}}};
    const auto submitQuery = [&](CancellationToken cancel = {}) {
        *reply = {};
        return queryPort.invoke([&](WorkspaceQueryToolPort& h) {
            return h.execute(pattern, cancel, [&](const PublicUpdate& update) { updates.append(update); }, reply);
        });
    };
    const auto answerQuery = [&](bool allow) {
        bool accepted = false;
        check(queryPort.withService([&](WorkspaceQueryToolPort& h) { accepted = h.answer(pattern.runId, pattern.actionId, allow); })
              .hasValue(), "Pattern approval unavailable");
        return accepted;
    };
    check(!result(submitQuery())->hasValue() && queryFiles->calls == 0, "Literal receipt did not reserve the pattern");
    pattern.runId = "forged-pattern";
    pattern.wireCallId = "forged";
    check(!result(submitQuery())->hasValue() && queryFiles->calls == 0, "Forged pattern reached Files");
    pattern.wireCallId = "model-pattern";
    pattern.runId = "granted-glob";
    querySource->approvedRun = pattern.runId;
    auto glob = submitQuery();
    check(!glob.isReady() && queryFiles->calls == 0 && querySource->checkouts == 0 &&
          readReceipt(querySource->journal, pattern.runId).value("status") == "awaiting", "Pattern dispatched before approval");
    action.runId = pattern.runId;
    check(!result(submit())->hasValue(), "Pending Glob allowed a simultaneous literal search");
    check(answerQuery(true) && result(glob)->hasValue() && reply->text.toUtf8() == querySource->readyBody &&
          reply->references.isEmpty(), "Glob did not deliver its authorized result");
    const auto paths = QJsonDocument::fromJson(reply->text.toUtf8()).object().value("paths").toArray();
    check(paths.size() == maxWorkspaceToolMatches && paths[0].toObject().value("modified_utc_ms").toDouble() == 1735689600123.0,
          "Glob projection lost path limit or modification time");
    const auto globProjection = querySource->readyBody;
    const auto globArtifact = artifactDocument(artifactKey(pattern.runId, pattern.actionId, querySource->scope, globProjection));
    const auto fullPaths = globArtifact.value("hits").toArray();
    check(globArtifact.value("kind") == "glob" && fullPaths.size() == 30 &&
          fullPaths.last().toObject().value("modified_utc_ms") == 1735689600152.0,
          "Glob artifact lost native paths or modification time");

    pattern.query.kind = WorkspaceQueryKind::Regex;
    pattern.query.include = "include-secret*.txt";
    check(!result(submitQuery())->hasValue() && queryFiles->calls == 1, "Completed Glob allowed the same Run to query by Regex");
    pattern.runId = "granted-regex";
    querySource->approvedRun = pattern.runId;
    auto regex = submitQuery();
    check(answerQuery(true) && result(regex)->hasValue() && reply->text.toUtf8() == querySource->readyBody, "Regex did not deliver");
    const auto matches = QJsonDocument::fromJson(reply->text.toUtf8()).object().value("matches").toArray();
    check(matches.size() < maxWorkspaceToolMatches && matches.at(0).toObject().value("column").toInt() == 2 &&
          matches.at(0).toObject().value("length").toInt() == 3 && querySource->completed == 2,
          "Regex projection lost its byte budget or match span");
    const auto regexKey = artifactKey(pattern.runId, pattern.actionId, querySource->scope, querySource->readyBody);
    const auto regexArtifact = artifactDocument(regexKey);
    const auto fullRegex = regexArtifact.value("hits").toArray();
    const auto lastRegex = fullRegex.last().toObject();
    check(regexArtifact.value("kind") == "regex" && fullRegex.size() == 30 && lastRegex.value("column") == 2 &&
          lastRegex.value("length") == 3 && lastRegex.value("sha256") == QString(64, 'a') &&
          lastRegex.value("excerpt").toString().startsWith("excerpt-secret"),
          "Regex artifact lost native positions or excerpts");
    const auto regexPath = action_journal::path(artifactDirectory, QString::fromLatin1(regexKey.id));
    QFile tampered(regexPath);
    check(tampered.open(QIODevice::ReadOnly), "Cannot stage artifact tamper");
    auto bytes = tampered.readAll();
    tampered.close();
    check(bytes.contains("excerpt-secret") && !bytes.contains("pattern-secret") && !bytes.contains("private-root"),
          "Artifact contains unrelated query or root data");
    const auto original = bytes;
    bytes.replace("excerpt-secret", "changed-secret");
    check(tampered.open(QIODevice::WriteOnly | QIODevice::Truncate) && tampered.write(bytes) == bytes.size(),
          "Cannot persist artifact tamper");
    tampered.close();
    check(!openArtifact(regexKey).hasValue(), "Artifact returned modified output after a digest mismatch");

    pattern.runId = "denied-pattern";
    auto deniedPattern = submitQuery();
    check(answerQuery(false) && !result(deniedPattern)->hasValue() && querySource->checkouts == 2 && queryFiles->calls == 2,
          "Denied pattern contacted its owner or Files");
    pattern.runId = "changed-directory";
    querySource->approvedRun = pattern.runId;
    querySource->changedDirectory = true;
    auto changedDirectory = submitQuery();
    check(!answerQuery(true) && !result(changedDirectory)->hasValue() && queryFiles->calls == 2,
          "Changed directory reached Files");
    querySource->changedDirectory = false;

    pattern.query = {WorkspaceQueryKind::Glob, "pattern-secret*", {}};
    pattern.runId = "mixed-query-result";
    querySource->approvedRun = pattern.runId;
    queryFiles->mixed = true;
    auto mixed = submitQuery();
    check(answerQuery(true) && !result(mixed)->hasValue() && reply->text.isEmpty(), "Glob emitted a mixed native result");
    queryFiles->mixed = false;
    pattern.runId = "out-of-scope-query";
    querySource->approvedRun = pattern.runId;
    queryFiles->outside = true;
    auto outsideQuery = submitQuery();
    check(answerQuery(true) && !result(outsideQuery)->hasValue() && reply->text.isEmpty() && querySource->completed == 2,
          "Glob ignored an out-of-scope path beyond the output budget");
    queryFiles->outside = false;

    pattern.runId = "retiring-pattern";
    querySource->approvedRun = pattern.runId;
    queryFiles->hold = true;
    auto pendingPattern = submitQuery();
    check(answerQuery(true) && !pendingPattern.isReady() && queryFiles->held, "Pattern fixture did not hold Files");
    auto removedQuery = queryFilesBinding.stop();
    waitFor([&] { return queryFiles->heldStop.isCancellationRequested(); });
    check(!pendingPattern.isReady(), "Pattern settled before its Files invocation drained");
    queryFiles->held->resolve();
    check(!result(pendingPattern)->hasValue() && checked(*result(removedQuery)).quiescent && !query().hasValue() &&
          search().hasValue() && readReceipt(querySource->journal, pattern.runId).value("status") == "cancelled",
          "Pattern retirement left its query active or removed literal search");
    queryFilesBinding = checked(kernel.mount(queryFilesRuntime));
    waitFor([&] { return query().hasValue(); });
    queryPort = checked(query());
    pattern.runId = "stale-pattern";
    check(!result(submitQuery())->hasValue() && queryFiles->calls == 5, "Replacement accepted a retired pattern catalog");
    check(queryCatalog()[0].generation != pattern.generation, "Pattern binding kept the same generation after replacement");
    pattern.runId = "artifact-write-failure";
    pattern.generation = queryCatalog()[0].generation;
    querySource->approvedRun = pattern.runId;
    queryFiles->hold = false;
    const auto blockedKey = artifactKey(pattern.runId, pattern.actionId, querySource->scope, globProjection);
    const auto blockedPath = action_journal::path(artifactDirectory, QString::fromLatin1(blockedKey.id));
    check(QDir().mkdir(blockedPath), "Cannot block the artifact destination");
    auto fallback = submitQuery();
    check(answerQuery(true) && result(fallback)->hasValue() && reply->text.toUtf8() == globProjection &&
          readReceipt(querySource->journal, pattern.runId).value("status") == "completed" && !openArtifact(blockedKey).hasValue(),
          "Optional artifact storage failure changed the authorized model result");
    check(QDir().rmdir(blockedPath), "Cannot remove blocked artifact destination");
    check(checked(*result(kernel.close())).quiescent, "Harness kernel did not close");
    const auto cleanup = [&] { return loom_ai::deleteHarnessLocalData(journal.path(), {QString::fromStdString(config)}); };
    check(!cleanup().hasValue() && QFile::exists(regexPath) && !artifactDirectory.entryList(QDir::Files).isEmpty(),
          "Data removal accepted a search artifact with a damaged digest");
    check(tampered.open(QIODevice::WriteOnly | QIODevice::Truncate) && tampered.write(original) == original.size(),
          "Cannot restore search artifact");
    tampered.close();
    check(cleanup().hasValue() && artifactDirectory.entryList(QDir::Files).isEmpty() &&
          QDir(journal.path()).entryList(QDir::Files).isEmpty(), "Search receipts or artifacts survived removal");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
