#pragma once

#include <loom_ai/action_receipts.hpp>
#include <loom_ai/workspace_read_artifact.hpp>
#include <QDir>

namespace action_journal {

inline constexpr qint64 maxReceiptBytes = 64 * 1024;
QString key(const QString& runId, const QString& actionId);
QString workspaceReadKey(const QString& runId);
QString path(const QDir& directory, const QString& key);
bool vacant(const QDir& directory, const QString& key);
bool validReceipt(const QString& key, const QJsonObject& record);
loom_ai::ports::ActionReceipt lookup(const QDir& directory, const QString& runId, const QString& actionId);
bool matchesReadArtifact(const QDir& directory, const loom_ai::ports::WorkspaceReadArtifactKey&);

} // namespace action_journal
