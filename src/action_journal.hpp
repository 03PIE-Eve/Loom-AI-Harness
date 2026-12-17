#pragma once

#include <loom_ai/action_receipts.hpp>
#include <loom_ai/platform_tools.hpp>
#include <loom_ai/workspace_read_artifact.hpp>
#include <QDir>

namespace action_journal {

inline constexpr qint64 maxReceiptBytes = 64 * 1024;
QString key(const QString& runId, const QString& actionId);
QString workspaceReadKey(const QString& runId);
QString path(const QDir& directory, const QString& key);
bool vacant(const QDir& directory, const QString& key);
/** @brief 首轮首个 Wuwe 动作是唯一允许的业务派发，沿用原有运行与动作联合键。 */
inline constexpr char platformAction[] = "step-1-action-1";
/** @brief 未知内容、错键、非规范记录均不能用作平台回执。 */
loom_ai::ports::PlatformReceipt platformReceipt(const QDir&, const QString& runId);
/** @brief 仅在原记录与预期前态一致时原子替换，不覆盖损坏或外来的数据。 */
bool commitPlatform(const QDir&, const loom_ai::ports::PlatformReceipt& next,
                    const loom_ai::ports::PlatformReceipt* previous);
bool validReceipt(const QString& key, const QJsonObject& record);
loom_ai::ports::ActionReceipt lookup(const QDir& directory, const QString& runId, const QString& actionId);
bool matchesReadArtifact(const QDir& directory, const loom_ai::ports::WorkspaceReadArtifactKey&);

} // namespace action_journal
