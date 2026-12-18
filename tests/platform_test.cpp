/** @file platform_test.cpp
 * @brief 使用真实 Harness 验证并发动作、日志写入失败与进程中断后的防重。
 */
#include "action_journal.hpp"
#include "local_data_uninstall.hpp"
#include "service.hpp"
#include <plugin_runtime/kernel.hpp>
#include <plugin_runtime/qt/scheduler.hpp>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <qt_windows.h>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace {
namespace pr = plugin_runtime;
namespace journal = action_journal;
using namespace loom_ai::ports;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

/** @brief 持续派发所有者线程回调，直到真实服务释放。 */
template<class Predicate>
void waitFor(Predicate ready)
{
    QElapsedTimer timer;
    timer.start();
    while (!ready()) {
        CHECK(timer.elapsed() < 5000);
        QCoreApplication::processEvents();
    }
}

/** @brief 测试替身保存彼此隔离的两轮桥回调，故意逆序完成。 */
struct FakeBridge final : PlatformToolsPort {
    struct Call {
        PlatformHooks hooks;
        std::shared_ptr<PlatformResult> output;
        pr::Promise<void> done;
    };
    QHash<QString, Call> pending;
    int dispatched = 0;
    PlatformOffer item{{"loom_42", "44313513-26d5-4243-a169-4d20b3adc4a4/42", {{"name", "loom_42"}}},
                       "document.stats", "1.0.0", 42, false};

    /** @brief 按当前代次返回。 */
    QVector<PlatformOffer> offers() const override { return {item}; }
    /** @brief 模拟有类型输入摘要，真实参数规则由桥单独覆盖。 */
    QByteArray fingerprint(const PlatformOffer&, const QByteArray& args) const override
    {
        return QCryptographicHash::hash(args, QCryptographicHash::Sha256).toHex();
    }
    /** @brief 不提前写入终态。 */
    Task invoke(PlatformOffer, PlatformAction action, PlatformHooks hooks, std::shared_ptr<PlatformResult> output) override
    {
        auto& call = pending[action.call.runId];
        call.hooks = std::move(hooks);
        call.output = std::move(output);
        return call.done.task();
    }
    /** @brief 落盘成功才算一次外部派发。 */
    void dispatch(const PlatformAction& action, quint64 operation)
    {
        auto& call = pending[action.call.runId];
        CHECK(!call.hooks.cancelled() && call.hooks.beforeDispatch(fingerprint(item, action.call.arguments)));
        ++dispatched;
        call.output->operation = operation;
        call.hooks.progress(operation, 50);
    }
    /** @brief 模拟已提交结果。 */
    void finish(const QString& run)
    {
        auto call = pending.take(run);
        call.output->projection = "public-" + run;
        call.output->state = PlatformState::Completed;
        call.done.resolve();
    }
};

/** @brief 实例真正持有写锁，关停后使用同一目录启动下一次验收。 */
struct Fixture {
    std::shared_ptr<FakeBridge> bridge = std::make_shared<FakeBridge>();
    pr::Kernel kernel{std::make_shared<pr::qt::QtScheduler>()};
    std::optional<pr::Instance> provider;
    std::optional<pr::ServiceRef<RunToolsPort>> port;
    QHash<QString, QStringList> updates;

    /** @brief 先装 Harness，后接入可选桥。 */
    explicit Fixture(QString dir)
    {
        const auto config = QJsonDocument(QJsonObject{{"journalDir", dir}}).toJson().toStdString();
        kernel.mount(kernel.registerPlugin("harness", activateHarness).value(), config).value();
        auto lookup = [&] { return kernel.services().find<RunToolsPort>({runToolsKey}); };
        waitFor([&] { return kernel.services().find<HarnessPort>({harnessKey}).hasValue(); });
        CHECK(!lookup().hasValue());
        provider = kernel.mount(kernel.registerPlugin("bridge", [this](pr::Context ctx) {
            ctx.provide<PlatformToolsPort>({platformToolsKey}, bridge).value();
            return pr::completedTask();
        }, {}, {pr::ServiceOutput::of<PlatformToolsPort>({platformToolsKey})}).value()).value();
        waitFor([&] { return lookup().hasValue(); });
        port = lookup().value();
    }

    /** @brief 真实模型回复的登记替身。 */
    PlatformAction admit(QString id)
    {
        PlatformAction action{{id, "wire-" + id, "loom_42", "private-" + id.toUtf8()},
                              journal::platformAction, bridge->item.tool.generation};
        port->withService([&](RunToolsPort& tools) {
            CHECK(tools.open(id, {}).size() == 1 && tools.open(id, {}).isEmpty());
            CHECK(tools.admit(action.call) && !tools.admit(action.call));
        }).value();
        return action;
    }

    /** @brief 对连续的恶意重放和合法请求使用相同的异步入口。 */
    Task invoke(PlatformAction action, std::shared_ptr<PlatformResult> output = std::make_shared<PlatformResult>())
    {
        return port->invoke([&](RunToolsPort& tools) {
            return tools.execute(action, [this, id = action.call.runId](const PublicUpdate& event) {
                updates[id].append(event.text);
            }, output);
        });
    }

    /** @brief 保证锁与所有受管租约都已释放。 */
    void close()
    {
        auto closing = kernel.close();
        waitFor([&] { return closing.isReady(); });
        CHECK(closing.tryResult()->value().quiescent);
    }
};

/** @brief 运行、调用、参数、代次、动作编号均须匹配，不能在两轮之间互换。 */
void concurrent()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    Fixture f(dir.path());
    const auto a = f.admit("a"), b = f.admit("b");
    const auto reject = [&](const PlatformAction& invalid) {
        auto task = f.invoke(invalid);
        waitFor([&] { return task.isReady(); });
        CHECK(!task.tryResult()->hasValue());
    };
    auto bad = a;
    bad.call.wireCallId = b.call.wireCallId;
    reject(bad);
    bad = a;
    bad.call.arguments = b.call.arguments;
    reject(bad);
    bad = a;
    bad.generation += "0";
    reject(bad);
    bad = a;
    bad.actionId += "0";
    reject(bad);
    CHECK(f.bridge->pending.isEmpty());
    auto first = f.invoke(a);
    auto second = f.invoke(b);
    reject(a);
    waitFor([&] { return f.bridge->pending.size() == 2; });
    f.bridge->dispatch(b, 9007199254740993ULL);
    CHECK(!f.updates["a"].join(" ").contains("50%") && f.updates["b"].join(" ").contains("50%"));
    f.bridge->finish("b");
    waitFor([&] { return second.isReady(); });
    CHECK(!first.isReady());
    f.bridge->dispatch(a, 8);
    f.bridge->finish("a");
    waitFor([&] { return first.isReady(); });
    CHECK(f.bridge->dispatched == 2);
    reject(a);
    f.port->withService([&](RunToolsPort& tools) {
        CHECK(tools.receipt("a", "wire-b").state == PlatformState::Absent);
        auto ra = tools.receipt("a", "wire-a"), rb = tools.receipt("b", "wire-b");
        CHECK(ra.operation == 8 && rb.operation == 9007199254740993ULL && ra.resultSha256 != rb.resultSha256);
        CHECK(ra.state == PlatformState::Completed && rb.state == PlatformState::Completed);
        tools.close("a");
        tools.close("b");
        CHECK(tools.open("a", {}).isEmpty());
    }).value();
    const auto stale = f.admit("c");
    f.bridge->item.tool.generation = "6b673ac2-b5ee-48ca-8998-09c3bdb8554f/42";
    reject(stale);

    // 桥退役只撤回运行工具，独立 Harness 和日志继续有效；重挂不能让旧工具引用复活。
    auto harness = f.kernel.services().find<HarnessPort>({harnessKey}).value();
    auto stopped = f.provider->stop();
    waitFor([&] { return stopped.isReady(); });
    CHECK(stopped.tryResult()->value().quiescent);
    auto lookup = [&] { return f.kernel.services().find<RunToolsPort>({runToolsKey}); };
    CHECK(!lookup().hasValue());
    CHECK(!f.port->withService([](RunToolsPort&) {}).hasValue());
    f.kernel.remount(*f.provider).value();
    waitFor([&] { return lookup().hasValue(); });
    CHECK(!f.port->withService([](RunToolsPort&) {}).hasValue());
    CHECK(harness.withService([](HarnessPort&) {}).hasValue());
    lookup().value().withService([](RunToolsPort& tools) {
        CHECK(tools.available() && tools.receipt("a", "wire-a").state == PlatformState::Completed);
    }).value();
    f.close();
    const auto file = journal::path(QDir(dir.path()), journal::key("a", a.actionId));
    QFile record(file);
    CHECK(record.open(QIODevice::ReadOnly));
    const auto bytes = record.readAll();
    CHECK(!bytes.contains("public-") && !bytes.contains("private-"));
    record.close();
    CHECK(record.open(QIODevice::WriteOnly | QIODevice::Truncate));
    CHECK(record.write(bytes + " ") == bytes.size() + 1);
    record.close();
    const auto config = QString::fromUtf8(QJsonDocument(QJsonObject{{"journalDir", dir.path()}}).toJson());
    CHECK(!loom_ai::deleteHarnessLocalData(dir.path(), {config}).hasValue() && QFile::exists(file));
    CHECK(record.open(QIODevice::WriteOnly | QIODevice::Truncate) && record.write(bytes) == bytes.size());
    record.close();
    CHECK(loom_ai::deleteHarnessLocalData(dir.path(), {config}).hasValue() && !QFile::exists(file));
}

/** @brief 子进程在指定边界直接退出，故意跳过析构与解锁。 */
void interrupt(const QString& stage, const QDir& dir)
{
    Fixture f(dir.path());
    const auto action = f.admit("crash");
    auto output = std::make_shared<PlatformResult>();
    auto task = f.invoke(action, output);
    waitFor([&] { return f.bridge->pending.size() == 1; });
    if (stage == "awaiting") std::_Exit(71);
    f.bridge->dispatch(action, 41);
    if (stage == "dispatching") std::_Exit(72);
    QFile outside(dir.filePath("export.txt"));
    CHECK(outside.open(QIODevice::WriteOnly | QIODevice::NewOnly) && outside.write("one") == 3 && outside.flush());
    outside.close();
    if (stage == "committed") std::_Exit(73);
    const auto file = journal::path(dir, journal::key("crash", action.actionId));
    HANDLE locked = CreateFileW(file.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(locked != INVALID_HANDLE_VALUE);
    f.bridge->finish("crash");
    waitFor([&] { return task.isReady(); });
    CHECK(output->state == PlatformState::Reconcile && output->projection.isEmpty());
    CloseHandle(locked);
    std::_Exit(74);
}

/** @brief 在原目录重新装载，检查外部效果与待核实项，不生成第二次派发。 */
void recovery()
{
    int code = 70;
    for (const auto* stage : {"awaiting", "dispatching", "committed", "disk-failure"}) {
        QTemporaryDir dir;
        CHECK(dir.isValid());
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"child", stage, dir.path()});
        CHECK(process.waitForFinished(10000) && process.exitCode() == ++code);
        Fixture f(dir.path());
        f.port->withService([&](RunToolsPort& tools) {
            const auto item = tools.receipt("crash", "wire-crash");
            CHECK(item.state == (code == 71 ? PlatformState::Cancelled : PlatformState::Reconcile));
            CHECK(item.operation == (code == 71 ? 0 : 41) && tools.open("crash", {}).isEmpty());
        }).value();
        CHECK(f.bridge->pending.isEmpty() && !f.bridge->dispatched);
        QFile file(dir.filePath("export.txt"));
        CHECK(file.exists() == (code > 72));
        if (file.exists()) CHECK(file.open(QIODevice::ReadOnly) && file.readAll() == "one");
        std::cout << stage << " PID=" << QCoreApplication::applicationPid() << " files=" << file.exists()
                  << " replay=" << f.bridge->dispatched << '\n';
        f.close();
    }
}
} // namespace

/** @brief 子进程和冷启动走相同的正式安装服务入口。 */
int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        if (args.size() == 4 && args[1] == "child") interrupt(args[2], QDir(args[3]));
        else if (args.value(1) == "concurrent") concurrent();
        else if (args.value(1) == "interrupted") recovery();
        else return 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
