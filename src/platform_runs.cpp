/** @file platform_runs.cpp
 * @brief 一轮一次的工具准入、模型调用登记、派发前持久化与真实结果交接。
 */
#include "platform_runs.hpp"
#include "action_journal.hpp"
#include <QCryptographicHash>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <optional>

namespace {
namespace pr = plugin_runtime;
using namespace loom_ai::ports;

/** @brief 冻结工具属于一个运行，关闭时立即撤销，已派发的调用由在途对象负责结算。 */
struct Run {
    QVector<PlatformOffer> offers;
    pr::CancellationToken cancellation;
    bool closed = false;
    std::optional<PlatformCall> admitted;
    QByteArray typedDigest;
    bool executing = false;
    bool attempted = false;

    /** @brief 只对原始调用字节、名称和调用编号同时相等的动作开放。 */
    bool matches(const PlatformCall& call) const
    {
        return admitted && call.runId == admitted->runId && call.wireCallId == admitted->wireCallId &&
               call.name == admitted->name && call.arguments == admitted->arguments;
    }
};

/** @brief 资源保留到服务返回真实结果，不把停止意图当作外部效果。 */
struct Pending final : std::enable_shared_from_this<Pending> {
    pr::Context context;
    QDir directory;
    std::shared_ptr<Run> run;
    PlatformReceipt record;
    Update update;
    std::shared_ptr<PlatformResult> output;
    std::shared_ptr<PlatformResult> incoming = std::make_shared<PlatformResult>();
    pr::Promise<void> done;
    bool journalFailed = false;

    /** @brief 日志与进度保持在同一所有者线程。 */
    Pending(pr::Context child, QDir dir, std::shared_ptr<Run> scope, PlatformReceipt receipt,
            Update observer, std::shared_ptr<PlatformResult> result)
        : context(std::move(child)), directory(std::move(dir)), run(std::move(scope)),
          record(std::move(receipt)), update(std::move(observer)), output(std::move(result)) {}

    /** @brief 停用、关闭、运行取消或日志异常都阻止后续派发。 */
    bool stopped() const
    {
        return journalFailed || run->closed || run->cancellation.isCancellationRequested() || !context.identity().hasValue();
    }

    /** @brief 失败后保留原记录，不允许再次派发或发送未持久化的结果。 */
    bool store(PlatformReceipt next)
    {
        if (journalFailed || !action_journal::commitPlatform(directory, next, &record)) {
            journalFailed = true;
            return false;
        }
        record = std::move(next);
        return true;
    }

    /** @brief 只输出公开状态，绝不把私有输入或批准编号写入历史。 */
    void report(const QString& id, const QString& text) const
    {
        if (update && !run->closed && context.identity().hasValue()) update({"platform." + id, "progress", text});
    }

    /** @brief 审批通过后先写派发事实，再允许桥调用业务。 */
    bool before(const QByteArray& digest)
    {
        if (record.state != PlatformState::Awaiting || stopped() || record.inputSha256 != digest) return false;
        auto next = record;
        next.state = PlatformState::Dispatching;
        return store(next);
    }

    /** @brief 无论回调次数，操作编号一经确立不能改变。 */
    void progress(quint64 operation, unsigned percent)
    {
        if (!operation || percent > 100 || record.state != PlatformState::Dispatching ||
            (record.operation && record.operation != operation)) {
            journalFailed = true;
            return;
        }
        if (!record.operation) {
            auto next = record;
            next.operation = operation;
            if (!store(next)) return;
        }
        report(QString::number(percent), QStringLiteral("%1 · %2%").arg(record.capability).arg(percent));
    }

    /** @brief 服务退役或无法核实提交状态时只登记待核实，不允许生成续写。 */
    void poll(Task call)
    {
        if (!call.isReady()) {
            QTimer::singleShot(10, [self = shared_from_this(), call] { self->poll(call); });
            return;
        }
        const bool dispatched = record.state == PlatformState::Dispatching;
        const auto state = incoming->state;
        const bool valid = call.tryResult()->hasValue() && (!record.operation || record.operation == incoming->operation) &&
            (dispatched ? (state == PlatformState::Completed || state == PlatformState::Withheld ||
                           state == PlatformState::Cancelled || state == PlatformState::Reconcile) :
                          (!incoming->operation && (state == PlatformState::Denied || state == PlatformState::Failed ||
                                                   state == PlatformState::Cancelled)));
        auto next = record;
        next.state = valid ? state : dispatched ? PlatformState::Reconcile : PlatformState::Failed;
        if (valid) next.operation = incoming->operation;
        if (next.state == PlatformState::Completed) {
            const auto bytes = incoming->projection.toUtf8();
            if (bytes.isEmpty() || bytes.size() > 16384) next.state = PlatformState::Reconcile;
            else next.resultSha256 = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
        }
        if (!store(next)) next.state = dispatched ? PlatformState::Reconcile : PlatformState::Failed;
        output->state = next.state;
        output->operation = next.operation;
        if (next.state == PlatformState::Completed) output->projection = incoming->projection;
        if (next.state == PlatformState::Withheld) report("withheld", QStringLiteral("业务已完成，结果未发送给模型"));
        if (next.state == PlatformState::Reconcile) report("unknown", QStringLiteral("业务结果待核实，请勿重复执行"));
        if (next.state == PlatformState::Completed) report("completed", QStringLiteral("业务已完成，结果已获准发送"));
        run->executing = false;
        done.resolve();
    }
};

/** @brief 只掌握服务引用、每轮冻结范围及日志目录，不依赖平台私有类型。 */
class Runs final : public RunToolsPort {
public:
    /** @brief 绑定单个可撤回的子实例及其服务引用。 */
    Runs(pr::Context context, QDir directory, pr::ServiceRef<PlatformToolsPort> bridge)
        : context_(std::move(context)), directory_(std::move(directory)), bridge_(bridge) {}

    /** @brief 没有获准工具时不提供预设。 */
    bool available() const override { return !offers().isEmpty(); }

    /** @brief 即使进程重开也不为已有动作的运行另行发放权利。 */
    QVector<ToolDescription> open(const QString& id, pr::CancellationToken cancel) override
    {
        if (id.trimmed().isEmpty() || id.size() > 256 || cancel.isCancellationRequested() || runs_.contains(id) ||
            !action_journal::vacant(directory_, action_journal::key(id, action_journal::platformAction))) return {};
        auto run = std::make_shared<Run>();
        run->offers = offers();
        if (run->offers.isEmpty()) return {};
        run->cancellation = cancel;
        runs_.insert(id, run);
        return descriptions(*run);
    }

    /** @brief 不允许在途替换工具或追加新发布能力。 */
    QVector<ToolDescription> tools(const QString& id) const override
    {
        auto run = current(id);
        return run ? descriptions(*run) : QVector<ToolDescription>{};
    }

    /** @brief 只登记来自本轮模型结算的一个动作，授权尚未开始。 */
    bool admit(PlatformCall call) override
    {
        auto run = current(call.runId);
        if (!run || run->admitted || call.wireCallId.trimmed().isEmpty() || call.wireCallId.size() > 256) return false;
        for (const auto& offer : run->offers) {
            if (offer.tool.name != call.name) continue;
            auto checked = bridge_.withService([&](PlatformToolsPort& bridge) {
                run->typedDigest = bridge.fingerprint(offer, call.arguments);
            });
            if (!checked.hasValue() || run->typedDigest.size() != 64) return false;
            run->admitted = std::move(call);
            return true;
        }
        return false;
    }

    /** @brief 登记、代次、预算与空闲日志键同时成立才可开始一次审批。 */
    Task execute(PlatformAction action, Update update, std::shared_ptr<PlatformResult> output) override
    {
        if (output) *output = {};
        auto run = current(action.call.runId);
        if (run && !run->attempted && run->matches(action.call) && output && action.actionId == action_journal::platformAction) {
            for (const auto& offer : run->offers) {
                if (offer.tool.name != action.call.name || offer.tool.generation != action.generation) continue;
                PlatformReceipt first{PlatformState::Awaiting, action.call.runId, action.actionId, action.call.wireCallId,
                    action.call.name, action.generation, offer.capability, offer.version, offer.revision, 0, run->typedDigest, {}};
                run->attempted = true;
                if (!action_journal::commitPlatform(directory_, first, nullptr))
                    return pr::failedTask(pr::makeError(pr::ErrorCode::ConfigIo, "Cannot reserve platform action"));
                run->executing = true;
                auto pending = std::make_shared<Pending>(context_, directory_, run, first, std::move(update), output);
                pending->report("awaiting", QStringLiteral("等待批准 · %1").arg(first.capability));
                auto call = bridge_.invoke([&](PlatformToolsPort& bridge) {
                    return bridge.invoke(offer, action, {
                        [pending] { return pending->stopped(); },
                        [pending](const QByteArray& digest) { return pending->before(digest); },
                        [pending](quint64 op, unsigned pct) { pending->progress(op, pct); }
                    }, pending->incoming);
                });
                pending->poll(call);
                return pending->done.task();
            }
        }
        return pr::failedTask(pr::makeError(pr::ErrorCode::InvalidArgument, "Unadmitted or duplicate platform action"));
    }

    /** @brief 按原调用编号读取已验证的记录。冷启动时已派发但缺终态的动作必须人工核实。 */
    PlatformReceipt receipt(const QString& id, const QString& wire) const override
    {
        auto item = action_journal::platformReceipt(directory_, id);
        if (item.runId != id || item.wireCallId != wire) return {};
        const auto run = runs_.value(id);
        if (!run || !run->executing) {
            if (item.state == PlatformState::Dispatching) item.state = PlatformState::Reconcile;
            if (item.state == PlatformState::Awaiting) item.state = PlatformState::Cancelled;
        }
        return item;
    }

    /** @brief 关闭只撤销授权资格，在途业务继续由 Pending 负责。 */
    void close(const QString& id) override
    {
        if (auto run = runs_.take(id)) run->closed = true;
    }

private:
    /** @brief 冲突的工具名不进入模型目录。 */
    QVector<PlatformOffer> offers() const
    {
        QVector<PlatformOffer> result;
        if (!context_.identity().hasValue() ||
            !bridge_.withService([&](PlatformToolsPort& bridge) { result = bridge.offers(); }).hasValue()) return {};
        QSet<QString> names;
        for (const auto& item : result) {
            if (item.tool.name.isEmpty() || item.tool.generation.isEmpty() || names.contains(item.tool.name)) return {};
            names.insert(item.tool.name);
        }
        return result;
    }

    /** @brief 只有本轮全部冻结项仍存在时允许继续。 */
    std::shared_ptr<Run> current(const QString& id) const
    {
        const auto run = runs_.value(id);
        if (!run || run->closed || run->cancellation.isCancellationRequested()) return {};
        const auto fresh = offers();
        for (const auto& selected : run->offers)
            if (std::none_of(fresh.cbegin(), fresh.cend(), [&](const auto& item) { return samePlatformOffer(item, selected); })) return {};
        return run;
    }

    /** @brief 模型只取投影后的工具描述。 */
    static QVector<ToolDescription> descriptions(const Run& run)
    {
        QVector<ToolDescription> result;
        for (const auto& item : run.offers) result.append(item.tool);
        return result;
    }

    pr::Context context_;
    QDir directory_;
    pr::ServiceRef<PlatformToolsPort> bridge_;
    QHash<QString, std::shared_ptr<Run>> runs_;
};
} // namespace

/** @brief 使用装配时固定的本代能力桥引用，避免在调用期间重新解析提供者。 */
plugin_runtime::Task<void> activatePlatformRuns(plugin_runtime::Context context, const QDir& directory,
                                                plugin_runtime::ServiceRef<PlatformToolsPort> bridge)
{
    auto service = std::make_shared<Runs>(context, directory, std::move(bridge));
    auto provided = context.provide<RunToolsPort>({runToolsKey}, std::move(service));
    return provided.hasValue() ? pr::completedTask() : pr::failedTask(provided.error());
}
