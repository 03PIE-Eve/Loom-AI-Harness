#include "service.hpp"
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTimer>
#include <cstdio>
#include <stdexcept>

using namespace plugin_runtime;
using namespace loom_ai::ports;
using Operation = plugin_runtime::Task<void>;

static void check(bool ok, const char* detail) { if (!ok) throw std::runtime_error(detail); }
template<class T> T checked(const Result<T>& result)
{
    if (!result.hasValue()) throw std::runtime_error(result.error().message);
    return result.value();
}

template<class Predicate> void waitFor(Predicate ready)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 3500) QCoreApplication::processEvents();
    check(ready(), "Timed out waiting for owner-thread completion");
}
template<class T> auto result(const plugin_runtime::Task<T>& task)
{
    waitFor([&] { return task.isReady(); });
    return task.tryResult();
}

class TestReader final : public MaterialToolPort {
public:
    ToolDescription describe() const override { return {"read_material", "fixture", {}}; }
    Operation read(Material material, CancellationToken stop, std::shared_ptr<ToolReply> reply) override
    {
        ++reads;
        reply->text = QString::fromUtf8(material.bytes);
        reply->references = QStringList{material.id};
        if (!hold) return completedTask();
        auto pending = std::make_shared<Promise<void>>();
        QObject::connect(&timer, &QTimer::timeout, &timer, [this, pending, stop] {
            if (stop.isCancellationRequested()) {
                timer.stop();
                pending->reject(makeError(ErrorCode::OperationCancelled, "fixture drained"));
            }
        });
        timer.start(5);
        return pending->task();
    }
    int reads = 0;
    bool hold = false;
    QTimer timer;
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        QTemporaryDir journal;
        check(journal.isValid(), "No test directory");
        const auto config = QJsonDocument(QJsonObject{{"journalDir", journal.path()}}).toJson().toStdString();
        auto scheduler = std::make_shared<qt::QtScheduler>();
        Kernel kernel(scheduler);
        const auto harnessRuntime = checked(kernel.registerPlugin("harness", activateHarness));
        auto harness = checked(kernel.mount(harnessRuntime, config));
        check(result(harness.whenActiveAfter())->hasValue(), "Harness activation failed");
        waitFor([&] { return kernel.services().find<HarnessPort>({harnessKey}).hasValue(); });
        auto port = checked(kernel.services().find<HarnessPort>({harnessKey}));
        auto tools = [&] {
            QVector<ToolDescription> entries;
            check(port.withService([&](HarnessPort& h) { entries = h.tools(); }).hasValue(), "Harness disappeared");
            return entries;
        };
        check(tools().isEmpty(), "Standalone Harness listed material tool");
        auto reader = std::make_shared<TestReader>();
        Runtime provider([&](Context ctx) {
            auto published = ctx.provide<MaterialToolPort>({materialsKey}, reader);
            return published.hasValue() ? completedTask() : failedTask(published.error());
        }, {}, {ServiceOutput::of<MaterialToolPort>({materialsKey})});
        checked(kernel.registerRuntime("fixture.reader", provider));
        auto materialProvider = checked(kernel.mount(provider));
        waitFor([&] { return !tools().isEmpty(); });
        Material snap{"m1", "sample.md", "secret bytes", QCryptographicHash::hash("secret bytes", QCryptographicHash::Sha256).toHex()};
        CancellationSource caller;
        RunInput input{"r", "read", {"m1"}, {snap}, caller.token()};
        ToolAction action{"r", "a", "read_material", tools().front().generation, {{"materialId", "m1"}}};
        auto reply = std::make_shared<ToolReply>();
        QVector<PublicUpdate> events;
        auto submit = [&] {
            return port.invoke([&](HarnessPort& h) {
                return h.execute(input, action, [&](const PublicUpdate& event) { events.push_back(event); }, reply);
            });
        };
        auto answer = [&](const QString& run, bool allow) {
            bool accepted = false;
            check(port.withService([&](HarnessPort& h) { accepted = h.answer(run, action.actionId, allow); }).hasValue(),
                  "Approval service unavailable");
            return accepted;
        };
        input.materialIds.clear();
        check(!result(submit())->hasValue(), "Out-of-scope reference accepted");
        input.materialIds = QStringList{"m1"};
        input.snapshots[0].bytes = "changed";
        check(!result(submit())->hasValue(), "Damaged snapshot accepted");
        input.snapshots[0] = snap;
        auto approved = submit();
        check(!approved.isReady() && events.back().kind == "approval_requested" && events.back().id == "a",
              "Missing approval binding");
        check(!answer("wrong-run", true) && reply->text.isEmpty() && reader->reads == 0, "Wrong run dispatched");
        check(answer("r", true) && result(approved)->hasValue() && reply->text == "secret bytes", "Authorized read failed");
        check(!answer("r", true) && !result(submit())->hasValue() && reader->reads == 1, "Completed action replayed");
        const auto files = QDir(journal.path()).entryList({"*.json"});
        check(files.size() == 1, "Missing journal result");
        QFile record(QDir(journal.path()).filePath(files.front()));
        check(record.open(QIODevice::ReadOnly), "Cannot read journal");
        const auto bytes = record.readAll();
        record.close();
        check(!bytes.contains("secret bytes") && bytes.contains("completed") && bytes.contains("resultSha256"),
              "Invalid journal payload");
        action.actionId = "deny";
        auto denied = submit();
        check(answer("r", false) && !result(denied)->hasValue() && reader->reads == 1, "Denied read dispatched");
        action.actionId = "cancel";
        auto cancel = submit();
        caller.requestCancel();
        check(!result(cancel)->hasValue() && !answer("r", true) && reader->reads == 1, "Cancelled approval remained usable");
        input.cancel = {};
        action.actionId = "retire-read";
        reader->hold = true;
        auto inFlight = submit();
        check(answer("r", true) && !inFlight.isReady(), "Fixture must hold tool invocation");
        auto removed = materialProvider.stop();
        check(!result(inFlight)->hasValue() && checked(*result(removed)).quiescent && tools().isEmpty(),
              "Tool removal did not cancel and drain its in-flight read");
        reader->hold = false;
        materialProvider = checked(kernel.mount(provider));
        waitFor([&] { return !tools().isEmpty(); });
        action.actionId = "old-generation";
        check(!result(submit())->hasValue() && reader->reads == 2, "Old generation dispatched into new tool");
        action.generation = tools().front().generation;
        action.actionId = "harness-retire";
        auto waiting = submit();
        auto stopped = harness.stop();
        check(!result(waiting)->hasValue() && checked(*result(stopped)).quiescent, "Harness retirement waited on approval");
        harness = checked(kernel.mount(harnessRuntime, config));
        waitFor([&] {
            auto found = kernel.services().find<HarnessPort>({harnessKey});
            if (!found.hasValue()) return false;
            port = found.value();
            return !tools().isEmpty();
        });
        action.actionId = "a";
        action.generation = tools().front().generation;
        check(!result(submit())->hasValue() && reader->reads == 2, "Persisted action replayed after restart");
        check(checked(*result(kernel.close())).quiescent, "Kernel did not close");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
