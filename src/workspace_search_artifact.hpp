#pragma once

#include <loom_ai/workspace_search_artifact.hpp>
#include <loom_ai/workspace_query_tool.hpp>
#include <loom_ai/workspace_read_artifact.hpp>
#include <QDir>

namespace workspace_search_artifact {
struct ArtifactStorage {
    const char* directory;
    qint64 maxStoredBytes;
    const char* unavailableMessage;
};
extern const ArtifactStorage searchStorage, readStorage;
// The caller supplies an already validated journal record for the same run.
bool matchesReceipt(const ArtifactStorage&, const QString& stem, const QJsonObject& record, const QJsonObject& receipt);
QByteArray body(const loom_ai::ports::WorkspaceMatches& full, const loom_ai::ports::WorkspaceMatches& projected);
QByteArray body(loom_ai::ports::WorkspaceQueryKind, const loom_ai::ports::WorkspaceQueryResult& full,
                const loom_ai::ports::WorkspaceQueryResult& projected);
void save(const QDir& journal, const loom_ai::ports::WorkspaceSearchArtifactKey&, const QByteArray& body);
plugin_runtime::Result<loom_ai::ports::WorkspaceSearchArtifact> open(
    const QDir& journal, const loom_ai::ports::WorkspaceSearchArtifactKey&);

bool save(const QDir& journal, const loom_ai::ports::WorkspaceReadArtifactKey&, const QByteArray& utf8);
plugin_runtime::Result<loom_ai::ports::WorkspaceReadArtifact> open(
    const QDir& journal, const loom_ai::ports::WorkspaceReadArtifactKey&);
void discard(const QDir& journal, const loom_ai::ports::WorkspaceReadArtifactKey&);
} // namespace workspace_search_artifact
