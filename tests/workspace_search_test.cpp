#include "action_journal.hpp"
#include "service.hpp"
#include <loom_ai/workspace_search_tool.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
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

QString receiptPath(const QDir& journal, const QString& run)
{
    return action_journal::path(journal, action_journal::key(run, {}));
}

QJsonObject readReceipt(const QDir& journal, const QString& run)
{
    QFile file(receiptPath(journal, run));
    check(file.open(QIODevice::ReadOnly), "Cannot open workspace search receipt");
    const auto bytes = file.readAll();
    check(!bytes.contains("private-root") && !bytes.contains("needle") && !bytes.contains("report.txt"),
          "Search receipt saved a private path, query or match");
    return QJsonDocument::fromJson(bytes).object();
}

class Authorization final : public WorkspaceSearchAuthorizationPort {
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
        ++completed;
        return Result<void>::success();
    }

    void discard(const WorkspaceSearchAction&, const QString&) override { ++discarded; }

    QDir journal;
    WorkspaceSearchScope scope;
    QString approvedRun;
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

void exercise()
{
    QTemporaryDir journal;
    check(journal.isValid(), "Cannot create workspace search journal");
    const auto config = QJsonDocument(QJsonObject{{"journalDir", journal.path()}}).toJson().toStdString();
    Kernel kernel(std::make_shared<qt::QtScheduler>());
    const auto harnessRuntime = checked(kernel.registerPlugin("harness", activateHarness));
    auto harness = checked(kernel.mount(harnessRuntime, config));
    check(result(harness.whenActiveAfter())->hasValue(), "Harness activation failed");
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
    check(checked(*result(harness.stop())).quiescent, "Harness did not release the journal");
    harness = checked(kernel.mount(harnessRuntime, config));
    waitFor([&] { return search().hasValue(); });
    port = checked(search());
    action.runId = "granted";
    action.actionId = "new-local-action";
    action.generation = description().generation;
    check(!result(submit())->hasValue() && files->calls == 5, "Completed Run dispatched a new search after restart");
    check(checked(*result(kernel.close())).quiescent, "Harness kernel did not close");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
