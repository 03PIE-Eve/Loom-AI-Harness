#pragma once

#include <loom_ai/workspace_query_tool.hpp>

namespace workspace_search {
bool validDigest(const QByteArray& digest);
bool validDirectory(const QString& directory);
bool validAction(const loom_ai::ports::WorkspaceSearchAction& action);
bool validAction(const loom_ai::ports::WorkspaceQueryAction& action);
QByteArray queryDigest(const loom_ai::ports::WorkspaceQuerySpec& query);
loom_ai::ports::WorkspaceMatches project(const loom_ai::ports::WorkspaceMatches& input, const QString& directory,
                                        const QString& query);
loom_ai::ports::WorkspaceQueryResult project(const loom_ai::ports::WorkspaceQueryResult& input, const QString& directory,
                                             const loom_ai::ports::WorkspaceQuerySpec& query);
} // namespace workspace_search
