#include "workspace_search.hpp"
#include <QDir>
#include <algorithm>
#include <stdexcept>

namespace workspace_search {
using namespace loom_ai::ports;

bool validDigest(const QByteArray& digest)
{
    return digest.size() == 64 && std::all_of(digest.cbegin(), digest.cend(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

namespace {
bool singleLine(const QString& value)
{
    return !value.contains(QChar::Null) && !value.contains('\r') && !value.contains('\n');
}

bool identifier(const QString& value)
{
    return !value.trimmed().isEmpty() && value.size() <= 256 && singleLine(value);
}

bool relativePath(const QString& path)
{
    if (path.isEmpty() || path.size() > 4096 || QDir::isAbsolutePath(path) || path.contains('\\') ||
        path.contains(':') || !singleLine(path)) return false;
    const auto parts = path.split('/');
    return std::none_of(parts.cbegin(), parts.cend(), [](const QString& part) {
        return part.isEmpty() || part == "." || part == "..";
    });
}
}

bool validDirectory(const QString& directory) { return directory.isEmpty() || relativePath(directory); }

bool validAction(const WorkspaceSearchAction& action)
{
    return identifier(action.runId) && identifier(action.actionId) && identifier(action.wireCallId) &&
           identifier(action.generation) && !action.query.trimmed().isEmpty() && action.query.size() <= 160 &&
           singleLine(action.query);
}

WorkspaceMatches project(const WorkspaceMatches& input, const QString& directory, const QString& query)
{
    if (input.matches.size() > 100 || input.skippedFiles < 0 || input.skippedFiles > 5000)
        throw std::invalid_argument("Unexpected workspace search limits");
    WorkspaceMatches result;
    result.skippedFiles = input.skippedFiles;
    result.truncated = input.truncated;
    const auto prefix = directory.isEmpty() ? QString{} : directory + '/';
    for (const auto& hit : input.matches) {
        if (!relativePath(hit.relativeFile) || !hit.relativeFile.startsWith(prefix) || hit.line < 1 ||
            hit.line > 32 * 1024 * 1024 || hit.excerpt.size() > 240 || hit.excerpt.contains(QChar::Null) ||
            !hit.excerpt.contains(query, Qt::CaseInsensitive) || !validDigest(hit.sha256))
            throw std::invalid_argument("Invalid or out-of-scope workspace match");
        if (result.matches.size() >= maxWorkspaceToolMatches) {
            result.truncated = true;
            continue;
        }
        result.matches.append(hit);
        if (workspaceSearchToolBody(result).size() > maxWorkspaceToolResultBytes) {
            result.matches.removeLast();
            result.truncated = true;
        }
    }
    return result;
}
} // namespace workspace_search
