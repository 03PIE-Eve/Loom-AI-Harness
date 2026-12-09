#include "action_journal.hpp"
#include "service.hpp"

#include <loom_ai/workspace_read_tool.hpp>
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
using Operation = plugin_runtime::Task<void>;

void check(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

template<class T> T checked(const Result<T>& result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return result.value();
}

void checked(const Result<void>& result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
}

template<class Predicate> void waitFor(Predicate predicate)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < 3500) QCoreApplication::processEvents();
    check(predicate(), "Timed out waiting for verified workspace read");
}

template<class T> auto settled(const plugin_runtime::Task<T>& task)
{
    waitFor([&] { return task.isReady(); });
    return *task.tryResult();
}

QByteArray digest(const QByteArray& bytes)
{
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
}

const QString file = QStringLiteral("selected/report-private.txt");
const QByteArray payload = QStringLiteral("prior line\nCONFIRMED-READ ")
    .append(QString(4000, QChar(0x6c34))).toUtf8();

QString readPath(const QDir& journal, const QString& run)
{
    return action_journal::path(journal, action_journal::workspaceReadKey(run));
}

QByteArray load(const QString& path)
{
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "Could not open Harness journal receipt");
    return file.readAll();
}

QJsonObject readReceipt(const QDir& journal, const QString& run)
{
    const auto bytes = load(readPath(journal, run));
    check(!bytes.contains("report-private") && !bytes.contains("private-root") &&
          !bytes.contains("CONFIRMED-READ") && !bytes.contains("prior line"),
          "Read journal retained private file content or path");
    return QJsonDocument::fromJson(bytes).object();
}

class Authorization final : public WorkspaceReadAuthorizationPort {
public:
    explicit Authorization(QDir directory) : journal(std::move(directory)),
        selection{{"workspace", {journal.filePath("private-root"), "verified-root"}, "selected"}, file, digest(payload), 2} {}

    Result<WorkspaceReadTicket> prepare(const WorkspaceReadAction& action) override
    {
        if (action.relativeFile != file || action.wireCallId != "wire-read")
            return Result<WorkspaceReadTicket>::failure(makeError(ErrorCode::InvalidArgument, "File was not discovered by this Run"));
        return Result<WorkspaceReadTicket>::success({action.actionId, workspaceReadSelectionDigest(selection)});
    }

    Result<WorkspaceReadSelection> checkout(const WorkspaceReadAction& action, const QString& ticket) override
    {
        ++checkouts;
        const auto row = readReceipt(journal, action.runId);
        check(row.value("status") == "dispatching" && row.value("harnessApproved") == true &&
              row.value("ownerCheckout") == false, "Owner checkout ran before dispatch checkpoint");
        if (ticket != action.actionId || !(approved == action))
            return Result<WorkspaceReadSelection>::failure(makeError(ErrorCode::InvalidArgument, "Owner approval is absent"));
        auto granted = selection;
        if (changedPath) granted.relativeFile = "selected/other.txt";
        return Result<WorkspaceReadSelection>::success(granted);
    }

    Result<void> complete(const WorkspaceReadReceipt& receipt, const QString& ticket, const WorkspaceText& snapshot) override
    {
        const auto row = readReceipt(journal, receipt.action.runId);
        const auto body = workspaceReadToolBody(selection, snapshot);
        check(ticket == receipt.action.actionId && receipt.action == approved && row.value("status") == "completed" &&
              row.value("ownerCheckout") == true && row.value("wireCallId") == approved.wireCallId &&
              row.value("selectionSha256").toString().toLatin1() == workspaceReadSelectionDigest(selection) &&
              body && row.value("fileSha256").toString().toLatin1() == digest(snapshot.utf8) &&
              receipt.fileSha256 == digest(snapshot.utf8) && receipt.resultSha256 == digest(*body) &&
              row.value("resultSha256").toString().toLatin1() == receipt.resultSha256,
              "Owner received an unverified result or an incomplete receipt");
        if (withdrawOnCompletion)
            return Result<void>::failure(makeError(ErrorCode::OperationCancelled, "Authorized scope retired"));
        accepted = *body;
        ++completed;
        return Result<void>::success();
    }

    void discard(const WorkspaceReadAction&, const QString&) override { ++discarded; }

    QDir journal;
    WorkspaceReadSelection selection;
    WorkspaceReadAction approved;
    QByteArray accepted;
    bool changedPath = false;
    bool withdrawOnCompletion = false;
    int checkouts = 0, completed = 0, discarded = 0;
};

class Files final : public WorkspaceFilesPort {
public:
    Operation identify(QString, CancellationToken, std::shared_ptr<WorkspaceRoot>) override
    {
        return failedTask(makeError(ErrorCode::InvalidArgument, "Read tool must use the approved root"));
    }

    Operation list(WorkspaceRoot, QString, CancellationToken, std::shared_ptr<WorkspaceListing>) override
    {
        return failedTask(makeError(ErrorCode::InvalidArgument, "Read tool must use the approved file"));
    }

    Operation readText(WorkspaceRoot root, QString relativeFile, QByteArray expected, CancellationToken cancel,
                       std::shared_ptr<WorkspaceText> output) override
    {
        ++reads;
        check(root.path.endsWith("private-root") && root.identity == "verified-root" && relativeFile == file &&
              expected == requestedSha, "Files received a different root, path or expected digest");
        output->utf8 = changed ? QByteArray("NEW FILE CONTENT") : payload;
        output->sha256 = digest(output->utf8);
        if (!hold) return completedTask();
        pending.emplace();
        stopped = cancel;
        return pending->task();
    }

    QByteArray requestedSha = digest(payload);
    bool changed = false, hold = false;
    int reads = 0;
    std::optional<Promise<void>> pending;
    CancellationToken stopped;
};

void exercise()
{
    QTemporaryDir directory;
    check(directory.isValid(), "Could not create temporary Harness journal");
    const QDir journal(directory.path());
    Kernel kernel(std::make_shared<qt::QtScheduler>());
    const auto config = QJsonDocument(QJsonObject{{"journalDir", directory.path()}}).toJson().toStdString();
    const auto harnessRuntime = checked(kernel.registerPlugin("harness", activateHarness));
    auto harness = checked(kernel.mount(harnessRuntime, config));
    checked(settled(harness.whenActiveAfter()));
    const auto read = [&] { return kernel.services().find<WorkspaceReadToolPort>({workspaceReadToolKey}); };
    check(!read().hasValue(), "Read tool appeared without Files and owner authorization");

    const auto files = std::make_shared<Files>();
    const auto filesRuntime = checked(kernel.registerPlugin("test.files", [files](Context ctx) {
        auto output = ctx.provide<WorkspaceFilesPort>({workspaceFilesKey}, files);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceFilesPort>({workspaceFilesKey})}));
    auto filesInstance = checked(kernel.mount(filesRuntime));
    checked(settled(filesInstance.whenActiveAfter()));
    check(!read().hasValue(), "Read tool appeared without owner authorization");

    auto owner = std::make_shared<Authorization>(journal);
    const auto ownerRuntime = checked(kernel.registerPlugin("test.owner", [owner](Context ctx) {
        auto output = ctx.provide<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey}, owner);
        return output.hasValue() ? completedTask() : failedTask(output.error());
    }, {}, {ServiceOutput::of<WorkspaceReadAuthorizationPort>({workspaceReadAuthorizationKey})}));
    auto ownerInstance = checked(kernel.mount(ownerRuntime));
    checked(settled(ownerInstance.whenActiveAfter()));
    waitFor([&] { return read().hasValue(); });
    const auto describe = [&] {
        ToolDescription description;
        checked(checked(read()).withService([&](WorkspaceReadToolPort& tool) { description = tool.describe(); }));
        return description;
    };
    const auto descriptor = describe();
    check(descriptor.name == workspaceReadToolName && !descriptor.generation.isEmpty(), "Read catalog lacked the tool or provider generation");

    WorkspaceReadAction action{"successful-run", "local-read", "wire-read", descriptor.generation, file};
    QVector<PublicUpdate> updates;
    std::shared_ptr<ToolReply> reply;
    const auto submit = [&] {
        updates.clear();
        reply = std::make_shared<ToolReply>();
        return checked(read()).invoke([&](WorkspaceReadToolPort& tool) {
            return tool.execute(action, {}, [&](const PublicUpdate& event) { updates.append(event); }, reply);
        });
    };
    const auto answer = [&](bool allow) {
        bool accepted = false;
        checked(checked(read()).withService([&](WorkspaceReadToolPort& tool) {
            accepted = tool.answer(action.runId, action.actionId, allow);
        }));
        return accepted;
    };

    const auto queryPath = action_journal::path(journal, action_journal::key(action.runId, {}));
    {
        QFile query(queryPath);
        check(query.open(QIODevice::WriteOnly) && query.write("completed search") == 16, "Could not seed separate search reservation");
    }
    action.relativeFile = "sibling/not-found.txt";
    check(!settled(submit()).hasValue() && updates.isEmpty() && files->reads == 0, "Forged discovery reached Files or approval");
    action.relativeFile = file;
    const auto success = submit();
    check(!success.isReady() && files->reads == 0 && updates.size() == 1 && updates.front().kind == "approval_requested" &&
          readReceipt(journal, action.runId).value("status") == "awaiting", "Read ran before second approval");
    owner->approved = action;
    check(answer(true) && settled(success).hasValue() && owner->completed == 1 && files->reads == 1 &&
          reply->text.toUtf8() == owner->accepted && reply->references.isEmpty(), "Approved result was not authorized and delivered exactly once");
    const auto parsed = QJsonDocument::fromJson(reply->text.toUtf8()).object();
    check(parsed.value("file") == file && parsed.value("first_line") == 2 && parsed.value("truncated") == true &&
          parsed.value("text").toString().startsWith("CONFIRMED-READ") && !reply->text.contains("prior line") &&
          reply->text.toUtf8().size() <= maxWorkspaceToolResultBytes, "Wrong bounded file excerpt");
    check(load(queryPath) == "completed search", "Read overwrote original search reservation");
    action.actionId = "new-read-same-run";
    check(!settled(submit()).hasValue() && files->reads == 1, "Run received a second read reservation");

    action.runId = "denied-run";
    const auto denied = submit();
    check(answer(false) && !settled(denied).hasValue() && owner->checkouts == 1 && files->reads == 1 && reply->text.isEmpty(),
          "Denied second approval reached checkout or Files");

    action.runId = "checkpoint-failed";
    const auto noCheckpoint = submit();
    const auto checkpoint = readPath(journal, action.runId);
    check(QFile::remove(checkpoint) && QDir().mkpath(checkpoint), "Could not simulate an unavailable dispatch checkpoint");
    check(answer(true) && !settled(noCheckpoint).hasValue() && owner->checkouts == 1 && files->reads == 1,
          "Failed durable checkpoint dispatched a read");

    action.runId = "owner-denied";
    const auto noOwner = submit();
    check(!answer(true) && !settled(noOwner).hasValue() && files->reads == 1, "Harness approval replaced LLM authorization");

    action.runId = "changed-scope";
    owner->approved = action;
    owner->changedPath = true;
    const auto changedPath = submit();
    check(!answer(true) && !settled(changedPath).hasValue() && files->reads == 1, "Changed file path reached Files");
    owner->changedPath = false;

    action.runId = "changed-content";
    owner->approved = action;
    files->changed = true;
    const auto stale = submit();
    check(answer(true) && !settled(stale).hasValue() && files->reads == 2 && owner->completed == 1 && reply->text.isEmpty(),
          "A replacement snapshot bypassed the discovered digest");

    action.runId = "glob-current-content";
    owner->approved = action;
    owner->selection.expectedSha256.clear();
    owner->selection.firstLine = 1;
    files->requestedSha.clear();
    const auto glob = submit();
    check(answer(true) && settled(glob).hasValue() && files->reads == 3 && owner->completed == 2 &&
          reply->text.contains("NEW FILE CONTENT"), "Authorized glob path did not read its current verified text");

    action.runId = "revoked-at-completion";
    owner->approved = action;
    owner->withdrawOnCompletion = true;
    const auto withdrawn = submit();
    check(answer(true) && !settled(withdrawn).hasValue() && owner->completed == 2 && reply->text.isEmpty() &&
          readReceipt(journal, action.runId).value("status") == "failed", "Revoked result escaped to the caller");

    owner->withdrawOnCompletion = false;
    files->hold = true;
    action.runId = "provider-retired";
    owner->approved = action;
    const auto retired = submit();
    check(answer(true) && files->pending.has_value() && !retired.isReady(), "Could not hold in-flight read");
    const auto stopping = filesInstance.stop();
    waitFor([&] { return files->stopped.isCancellationRequested(); });
    files->pending->resolve();
    check(!settled(retired).hasValue() && checked(settled(stopping)).quiescent &&
          !read().hasValue() && reply->text.isEmpty(), "Files retirement did not stop and discard its result");
    filesInstance = checked(kernel.mount(filesRuntime));
    checked(settled(filesInstance.whenActiveAfter()));
    waitFor([&] { return read().hasValue(); });
    check(describe().generation != descriptor.generation, "Replacement Files binding reused the retired generation");
    action.runId = "old-generation";
    check(!settled(submit()).hasValue() && files->reads == 5, "Old generation could read through replacement binding");

    check(checked(settled(kernel.close())).quiescent, "Harness kernel retained workspace read resources");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); }
    catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
