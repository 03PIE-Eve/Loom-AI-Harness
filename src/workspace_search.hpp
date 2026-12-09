#pragma once

#include <loom_ai/workspace_search_tool.hpp>

namespace workspace_search {
bool validDigest(const QByteArray& digest);
bool validDirectory(const QString& directory);
bool validAction(const loom_ai::ports::WorkspaceSearchAction& action);
loom_ai::ports::WorkspaceMatches project(const loom_ai::ports::WorkspaceMatches& input, const QString& directory,
                                        const QString& query);
} // namespace workspace_search
