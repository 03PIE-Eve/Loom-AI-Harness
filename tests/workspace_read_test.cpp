#include "action_journal.hpp"
#include "local_data_uninstall.hpp"
#include "service.hpp"

#include <loom_ai/workspace_read_artifact.hpp>
#include <loom_ai/workspace_read_tool.hpp>
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QSaveFile>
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
        output->utf8 = changed ? QByteArray("NEW FILE CONTENT") : contents;
        output->sha256 = digest(output->utf8);
        if (!hold) return completedTask();
        pending.emplace();
        stopped = cancel;
        return pending->task();
    }

    QByteArray requestedSha = digest(payload);
    QByteArray contents = payload;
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

auto keyFields(const WorkspaceReadArtifactKey& key)
{
    return std::tie(key.id, key.workspaceId, key.runId, key.actionId, key.selectionSha256, key.projectionSha256, key.fileSha256);
}

class ArtifactAuthorization final : public WorkspaceReadArtifactAuthorizationPort {
public:
    ArtifactAuthorization(const Authorization& owner, const Files& files) : owner(owner), files(files) {}

    Result<bool> retain(const WorkspaceReadAction& action, const WorkspaceReadTicket& ticket,
                        const WorkspaceReadSelection& selection) override
    {
        ++retained;
        const auto row = readReceipt(owner.journal, action.runId);
        check(action == owner.approved && files.reads == expectedReads && owner.checkouts == expectedCheckouts + 1 &&
              row.value("status") == "dispatching" && row.value("harnessApproved") == true &&
              ticket.id == action.actionId && ticket.selectionSha256 == workspaceReadSelectionDigest(owner.selection) &&
              workspaceReadSelectionDigest(selection) == ticket.selectionSha256,
              "Full read retention preceded durable approval and owner checkout, or changed the selected scope");
        if (denyRetain) return Result<bool>::failure(makeError(ErrorCode::OperationCancelled, "Artifact grant withdrawn"));
        return Result<bool>::success(optIn);
    }

    Result<void> publish(const WorkspaceReadReceipt& receipt, const QString& ticket, const WorkspaceReadArtifactKey& key) override
    {
        ++publications;
        const auto& action = receipt.action;
        const auto row = readReceipt(owner.journal, action.runId);
        const QDir storage(owner.journal.filePath("workspace-read-artifacts"));
        const auto stored = action_journal::path(storage, QString::fromLatin1(key.id));
        check(action == owner.approved && ticket == action.actionId && owner.completed == expectedCompletions + 1 &&
              files.reads == expectedReads + 1 && row.value("status") == "completed" && row.value("ownerCheckout") == true &&
              key.workspaceId == owner.selection.scope.workspaceId && key.runId == action.runId && key.actionId == action.actionId &&
              key.selectionSha256 == receipt.selectionSha256 && key.fileSha256 == receipt.fileSha256 &&
              key.projectionSha256 == receipt.resultSha256 && key.projectionSha256 == digest(owner.accepted) &&
              validWorkspaceReadArtifactKey(key) && key.id == workspaceReadArtifactId(ticket, key) && !load(stored).isEmpty(),
              "Publication lacked durable bytes, a verified completed receipt, or the exact owner tuple");
        if (denyPublish) return Result<void>::failure(makeError(ErrorCode::OperationCancelled, "Artifact publication withdrawn"));
        published = key;
        return Result<void>::success();
    }

    Result<void> authorizeOpen(const WorkspaceReadArtifactKey& key) override
    {
        ++opens;
        if (published && keyFields(key) == keyFields(*published) && key.workspaceId == audience) return Result<void>::success();
        return Result<void>::failure(makeError(ErrorCode::InvalidArgument, "Artifact is outside the current history owner"));
    }

    const Authorization& owner;
    const Files& files;
    QString audience = QStringLiteral("workspace");
    std::optional<WorkspaceReadArtifactKey> published;
    bool optIn = false, denyRetain = false, denyPublish = false;
    int expectedReads = 0, expectedCheckouts = 0, expectedCompletions = 0;
    int retained = 0, publications = 0, opens = 0;
};

template<class Port>
auto registerFixture(Kernel& kernel, const char* name, const char* key, std::shared_ptr<Port> provider)
{
    return checked(kernel.registerPlugin(name, [key, provider = std::move(provider)](Context context) {
        const auto provided = context.provide<Port>({key}, provider);
        return provided.hasValue() ? completedTask() : failedTask(provided.error());
    }, {}, {ServiceOutput::of<Port>({key})}));
}

Result<WorkspaceReadArtifact> openArtifact(Kernel& kernel, const WorkspaceReadArtifactKey& key)
{
    const auto service = kernel.services().find<WorkspaceReadArtifactPort>({workspaceReadArtifactKey});
    if (!service.hasValue()) return Result<WorkspaceReadArtifact>::failure(service.error());
    std::optional<Result<WorkspaceReadArtifact>> opened;
    const auto access = service.value().withService([&](WorkspaceReadArtifactPort& provider) { opened.emplace(provider.open(key)); });
    return access.hasValue() ? std::move(*opened) : Result<WorkspaceReadArtifact>::failure(access.error());
}

void awaitArtifactOwner(Kernel& kernel, const ArtifactAuthorization& owner)
{
    const QByteArray hex(64, 'a');
    const WorkspaceReadArtifactKey unknown{hex, "workspace", "binding-check-run", "binding-check-action", hex, hex, hex};
    const auto before = owner.opens;
    waitFor([&] {
        if (owner.opens != before) return true;
        check(!openArtifact(kernel, unknown).hasValue(), "An unknown artifact passed authorization while binding");
        return owner.opens != before;
    });
}

void writeFixture(const QString& path, const QByteArray& contents)
{
    QSaveFile file(path);
    check(file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size() && file.commit(),
          "Could not mutate isolated artifact storage for a negative check");
}

void exerciseArtifacts()
{
    QTemporaryDir directory;
    check(directory.isValid(), "Could not create isolated read artifact storage");
    const QDir journal(directory.path());
    const QDir storage(journal.filePath("workspace-read-artifacts"));
    const auto filesOnDisk = [&] { return storage.entryList(QDir::Files | QDir::Hidden); };
    const auto config = QJsonDocument(QJsonObject{{"journalDir", directory.path()}}).toJson().toStdString();
    Kernel kernel(std::make_shared<qt::QtScheduler>());
    const auto harness = checked(kernel.mount(checked(kernel.registerPlugin("harness.artifact-test", activateHarness)), config));
    checked(settled(harness.whenActiveAfter()));
    const auto files = std::make_shared<Files>();
    const auto filesInstance = checked(kernel.mount(registerFixture<WorkspaceFilesPort>(kernel, "artifact.files", workspaceFilesKey, files)));
    checked(settled(filesInstance.whenActiveAfter()));
    const auto owner = std::make_shared<Authorization>(journal);
    const auto source = checked(kernel.mount(registerFixture<WorkspaceReadAuthorizationPort>(kernel, "artifact.read-owner", workspaceReadAuthorizationKey, owner)));
    checked(settled(source.whenActiveAfter()));
    const auto findRead = [&] { return kernel.services().find<WorkspaceReadToolPort>({workspaceReadToolKey}); };
    waitFor([&] { return findRead().hasValue(); });
    auto tool = checked(findRead());
    ToolDescription description;
    checked(tool.withService([&](WorkspaceReadToolPort& provider) { description = provider.describe(); }));

    const auto artifactOwner = std::make_shared<ArtifactAuthorization>(*owner, *files);
    QVector<PublicUpdate> updates;
    std::shared_ptr<ToolReply> reply;
    WorkspaceReadAction action{{}, "local-read", "wire-read", description.generation, file};
    const auto submit = [&](const char* run, CancellationToken cancel = {}) {
        action.runId = QString::fromLatin1(run);
        owner->approved = action;
        artifactOwner->expectedReads = files->reads;
        artifactOwner->expectedCheckouts = owner->checkouts;
        artifactOwner->expectedCompletions = owner->completed;
        updates.clear();
        reply = std::make_shared<ToolReply>();
        auto pending = tool.invoke([&](WorkspaceReadToolPort& provider) {
            return provider.execute(action, cancel, [&](const PublicUpdate& update) { updates.append(update); }, reply);
        });
        check(!pending.isReady() && files->reads == artifactOwner->expectedReads &&
              owner->checkouts == artifactOwner->expectedCheckouts && updates.size() == 1 &&
              updates.front().kind == "approval_requested" && readReceipt(journal, action.runId).value("status") == "awaiting",
              "A read started before its specific approval");
        return pending;
    };
    const auto answer = [&](bool allow = true) {
        bool accepted = false;
        checked(tool.withService([&](WorkspaceReadToolPort& provider) { accepted = provider.answer(action.runId, action.actionId, allow); }));
        return accepted;
    };
    const auto setSnapshot = [&](const QByteArray& bytes) {
        files->contents = bytes;
        files->requestedSha = owner->selection.expectedSha256 = digest(bytes);
    };
    const QByteArray tail("\nORIGINAL-HARNESS-ONLY-TAIL\n");
    const auto large = payload + tail;
    setSnapshot(large);
    const auto withoutArtifactOwner = submit("legacy-no-retention-port");
    check(answer() && settled(withoutArtifactOwner).hasValue() && filesOnDisk().isEmpty(),
          "The legacy route required an optional owner or saved a full artifact");
    const auto legacy = reply->text.toUtf8();
    const auto projection = QJsonDocument::fromJson(legacy).object();
    check(projection.size() == 4 && projection.value("file") == file && projection.value("first_line") == 2 &&
          projection.value("truncated") == true && projection.value("text").toString().startsWith("CONFIRMED-READ") &&
          legacy.size() <= maxWorkspaceToolResultBytes && !legacy.contains(tail.trimmed()) && !legacy.contains("prior line"),
          "The legacy model projection exceeded its original bounded source fields");

    const auto authorization = registerFixture<WorkspaceReadArtifactAuthorizationPort>(kernel, "artifact.owner", workspaceReadArtifactAuthorizationKey, artifactOwner);
    auto authorizationInstance = checked(kernel.mount(authorization));
    checked(settled(authorizationInstance.whenActiveAfter()));
    awaitArtifactOwner(kernel, *artifactOwner);
    const auto optOut = submit("legacy-explicit-opt-out");
    check(answer(), "Explicit opt-out blocked legacy read approval");
    checked(settled(optOut));
    check(reply->text.toUtf8() == legacy && artifactOwner->retained == 1 && artifactOwner->publications == 0 &&
          filesOnDisk().isEmpty(), "Explicit opt-out changed or persisted the legacy projection");

    artifactOwner->optIn = true;
    const auto denied = submit("artifact-user-denied");
    check(answer(false) && !settled(denied).hasValue() && artifactOwner->retained == 1 &&
          files->reads == artifactOwner->expectedReads && filesOnDisk().isEmpty(), "User denial reached full-read retention or Files");
    artifactOwner->denyRetain = true;
    const auto revoked = submit("artifact-grant-withdrawn");
    answer();
    check(!settled(revoked).hasValue() && artifactOwner->retained == 2 && files->reads == artifactOwner->expectedReads &&
          reply->text.isEmpty() && filesOnDisk().isEmpty(), "Revoked artifact grant still read or delivered data");
    artifactOwner->denyRetain = false;

    setSnapshot("small skipped first line\nsmall retained second line");
    const auto small = submit("small-read-opted-in");
    check(answer() && settled(small).hasValue() && reply->text.contains("small retained second line") &&
          !reply->text.contains("small skipped first line") && artifactOwner->publications == 0 && filesOnDisk().isEmpty(),
          "A small read written from a later line created a full artifact");

    setSnapshot(large);
    files->changed = true;
    const auto changed = submit("artifact-content-changed");
    check(answer() && !settled(changed).hasValue() && reply->text.isEmpty() && artifactOwner->publications == 0 && filesOnDisk().isEmpty(),
          "Replacement content produced a full artifact or model result");
    files->changed = false;

    files->hold = true;
    CancellationSource cancelled;
    const auto stopped = submit("artifact-caller-cancel", cancelled.token());
    check(answer() && files->pending.has_value() && !stopped.isReady(), "Could not suspend the opted-in Files read");
    cancelled.requestCancel();
    waitFor([&] { return files->stopped.isCancellationRequested(); });
    files->pending->resolve();
    check(!settled(stopped).hasValue() && reply->text.isEmpty() && artifactOwner->publications == 0 && filesOnDisk().isEmpty(),
          "A cancelled full read reached storage or the model");

    const auto retired = submit("artifact-owner-retired");
    check(answer() && files->pending.has_value() && !retired.isReady(), "Could not hold the authorized read before owner retirement");
    const auto stopping = authorizationInstance.stop();
    waitFor([&] { return !kernel.services().find<WorkspaceReadArtifactAuthorizationPort>({workspaceReadArtifactAuthorizationKey}).hasValue(); });
    files->pending->resolve();
    check(!settled(retired).hasValue() && checked(settled(stopping)).quiescent && reply->text.isEmpty() &&
          artifactOwner->publications == 0 && filesOnDisk().isEmpty(), "An opted-in result escaped retirement of its authorizer");
    files->hold = false;
    authorizationInstance = checked(kernel.mount(authorization));
    checked(settled(authorizationInstance.whenActiveAfter()));
    awaitArtifactOwner(kernel, *artifactOwner);

    artifactOwner->denyPublish = true;
    const auto unpublished = submit("artifact-publication-denied");
    check(answer() && !settled(unpublished).hasValue() && artifactOwner->publications == 1 && reply->text.isEmpty() &&
          filesOnDisk().isEmpty() && readReceipt(journal, action.runId).value("status") == "failed",
          "Rejected publication exposed staged bytes or an accepted receipt");
    artifactOwner->denyPublish = false;

    const auto completed = submit("artifact-approved");
    check(answer() && settled(completed).hasValue() && artifactOwner->publications == 2 && artifactOwner->published &&
          reply->text.toUtf8() == legacy && reply->references.isEmpty(), "Opted-in read changed the bounded model result");
    const auto key = *artifactOwner->published;
    const auto filename = action_journal::path(storage, QString::fromLatin1(key.id));
    const auto recordBytes = load(filename);
    const auto record = QJsonDocument::fromJson(recordBytes).object();
    check(filesOnDisk().size() == 1 && record.value("byte_length") == large.size() &&
          QByteArray::fromBase64(record.value("utf8_base64").toString().toLatin1()) == large && key.fileSha256 == digest(large) &&
          record.value("run_id") == key.runId && record.value("workspace_id") == key.workspaceId &&
          !recordBytes.contains("private-root") && !recordBytes.contains("report-private") && !legacy.contains(key.id),
          "The persisted artifact did not preserve exact UTF-8 or exposed source identity outside its metadata");
    for (const auto& update : updates)
        check(!update.text.contains(QString::fromLatin1(tail.trimmed())) && !update.text.contains(QString::fromLatin1(key.id)),
              "A private artifact body or locator escaped via Harness public updates");
    const auto openChecks = artifactOwner->opens;
    check(checked(openArtifact(kernel, key)).utf8 == large && artifactOwner->opens == openChecks + 1,
          "Exact authorized open did not return saved bytes");
    artifactOwner->audience = QStringLiteral("foreign-workspace");
    check(!openArtifact(kernel, key).hasValue() && artifactOwner->opens == openChecks + 2,
          "Open reused prior authorization under a crossed owner");
    artifactOwner->audience = key.workspaceId;
    auto foreign = key;
    foreign.runId = QStringLiteral("foreign-run");
    check(!openArtifact(kernel, foreign).hasValue(), "An artifact opened through a different Run");

    auto modified = record;
    auto corrupt = large;
    corrupt[0] = 'X';
    modified.insert("utf8_base64", QString::fromLatin1(corrupt.toBase64()));
    writeFixture(filename, QJsonDocument(modified).toJson(QJsonDocument::Compact));
    check(!openArtifact(kernel, key).hasValue(), "Canonical storage with altered UTF-8 passed its original digest");
    writeFixture(filename, recordBytes);
    const auto receiptPath = readPath(journal, key.runId);
    const auto receiptBytes = load(receiptPath);
    auto receipt = QJsonDocument::fromJson(receiptBytes).object();
    receipt.insert("resultSha256", QString(64, QChar('f')));
    writeFixture(receiptPath, QJsonDocument(receipt).toJson(QJsonDocument::Compact));
    check(!openArtifact(kernel, key).hasValue(), "Valid artifact bytes ignored a changed durable read receipt");
    writeFixture(receiptPath, receiptBytes);
    check(checked(settled(kernel.close())).quiescent, "Artifact test kernel retained workspace read resources");

    Kernel reopened(std::make_shared<qt::QtScheduler>());
    const auto fresh = checked(reopened.mount(checked(reopened.registerPlugin("harness.artifact-reopen", activateHarness)), config));
    checked(settled(fresh.whenActiveAfter()));
    check(!openArtifact(reopened, key).hasValue(), "Cold storage opened without a current authorization service");
    const auto coldOwner = std::make_shared<ArtifactAuthorization>(*owner, *files);
    coldOwner->published = key;
    const auto cold = checked(reopened.mount(registerFixture<WorkspaceReadArtifactAuthorizationPort>(reopened, "artifact.cold-owner", workspaceReadArtifactAuthorizationKey, coldOwner)));
    checked(settled(cold.whenActiveAfter()));
    awaitArtifactOwner(reopened, *coldOwner);
    const auto readsBeforeReopen = files->reads;
    const auto coldOpenChecks = coldOwner->opens;
    check(checked(openArtifact(reopened, key)).utf8 == large && coldOwner->opens == coldOpenChecks + 1 && files->reads == readsBeforeReopen,
          "Cold authorized open did not restore exact stored bytes without rereading the source");
    check(checked(settled(reopened.close())).quiescent, "Reopened artifact kernel retained resources");
    const auto cleanup = [&] { return loom_ai::deleteHarnessLocalData(directory.path(), {QString::fromStdString(config)}); };
    writeFixture(receiptPath, QJsonDocument(receipt).toJson(QJsonDocument::Compact));
    check(!cleanup().hasValue() && load(filename) == recordBytes, "Removed a read artifact repudiated by its receipt");
    writeFixture(receiptPath, receiptBytes);
    check(cleanup().hasValue() && filesOnDisk().isEmpty() && journal.entryList(QDir::Files).isEmpty(),
          "Read receipts or artifacts survived removal");
}
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { exercise(); exerciseArtifacts(); }
    catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
