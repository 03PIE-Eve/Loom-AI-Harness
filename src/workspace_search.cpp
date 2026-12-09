#include "workspace_search.hpp"
#include <QCryptographicHash>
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

template<typename Action>
bool validActionIds(const Action& action)
{
    return identifier(action.runId) && identifier(action.actionId) &&
           identifier(action.wireCallId) && identifier(action.generation);
}

bool scopedPath(const QString& path, const QString& prefix)
{
    return path.startsWith(prefix) && relativePath(path);
}

bool validMatch(const WorkspaceMatch& hit, const QString& prefix)
{
    return scopedPath(hit.relativeFile, prefix) && hit.line >= 1 && hit.line <= 32 * 1024 * 1024 &&
           hit.excerpt.size() <= 240 && !hit.excerpt.contains(QChar::Null) && validDigest(hit.sha256);
}

template<typename Hit, typename Serialize>
void appendBounded(QVector<Hit>& hits, const Hit& hit, bool& truncated, Serialize&& body)
{
    if (hits.size() >= maxWorkspaceToolMatches) {
        truncated = true;
        return;
    }
    hits.append(hit);
    if (body().size() > maxWorkspaceToolResultBytes) {
        hits.removeLast();
        truncated = true;
    }
}
}

bool validDirectory(const QString& directory) { return directory.isEmpty() || relativePath(directory); }

bool validAction(const WorkspaceSearchAction& action)
{
    return validActionIds(action) && !action.query.trimmed().isEmpty() && action.query.size() <= 160 &&
           singleLine(action.query);
}

bool validAction(const WorkspaceQueryAction& action)
{
    return validActionIds(action) && validWorkspaceQuerySpec(action.query);
}

bool validAction(const WorkspaceReadAction& action)
{
    return validActionIds(action) && validWorkspaceReadPath(action.relativeFile);
}

bool validScope(const WorkspaceSearchScope& scope)
{
    return !scope.workspaceId.isEmpty() && QDir::isAbsolutePath(scope.root.path) &&
           !scope.root.identity.isEmpty() && validDirectory(scope.relativeDirectory);
}

bool validSelection(const WorkspaceReadAction& action, const WorkspaceReadSelection& selection)
{
    if (!validScope(selection.scope) || selection.relativeFile != action.relativeFile || selection.firstLine < 1 ||
        (!selection.expectedSha256.isEmpty() && !validDigest(selection.expectedSha256))) return false;
    const auto& directory = selection.scope.relativeDirectory;
    return directory.isEmpty() || selection.relativeFile.startsWith(directory + '/');
}

QByteArray queryDigest(const WorkspaceQuerySpec& query)
{
    const auto bytes = QJsonDocument(QJsonArray{workspaceQueryToolName(query.kind), query.pattern, query.include})
        .toJson(QJsonDocument::Compact);
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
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
        if (!validMatch(hit, prefix) || !hit.excerpt.contains(query, Qt::CaseInsensitive))
            throw std::invalid_argument("Invalid or out-of-scope workspace match");
        appendBounded(result.matches, hit, result.truncated, [&] { return workspaceSearchToolBody(result); });
    }
    return result;
}

WorkspaceQueryResult project(const WorkspaceQueryResult& input, const QString& directory, const WorkspaceQuerySpec& query)
{
    const bool glob = query.kind == WorkspaceQueryKind::Glob;
    if (input.skippedFiles < 0 || input.skippedFiles > 5000 ||
        (glob ? !input.matches.isEmpty() || input.paths.size() > maxWorkspaceQueryMatches
              : !input.paths.isEmpty() || input.matches.size() > maxWorkspaceQueryMatches))
        throw std::invalid_argument("Unexpected workspace query result shape or limits");

    WorkspaceQueryResult result;
    result.skippedFiles = input.skippedFiles;
    result.truncated = input.truncated;
    const auto prefix = directory.isEmpty() ? QString{} : directory + '/';
    const auto body = [&] { return workspaceQueryToolBody(query.kind, result); };
    constexpr qint64 maxExactJsonInteger = 9007199254740991LL;
    for (const auto& hit : input.paths) {
        if (!scopedPath(hit.relativeFile, prefix) || hit.modifiedUtcMilliseconds < -maxExactJsonInteger ||
            hit.modifiedUtcMilliseconds > maxExactJsonInteger)
            throw std::invalid_argument("Invalid or out-of-scope workspace path");
        appendBounded(result.paths, hit, result.truncated, body);
    }
    for (const auto& hit : input.matches) {
        if (!validMatch(hit.match, prefix) || hit.column < 0 || hit.length < 0 ||
            qint64(hit.column) + hit.length > 32 * 1024 * 1024)
            throw std::invalid_argument("Invalid or out-of-scope workspace regex match");
        appendBounded(result.matches, hit, result.truncated, body);
    }
    return result;
}
} // namespace workspace_search
