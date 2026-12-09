#include "workspace_search_artifact.hpp"
#include "action_journal.hpp"
#include "workspace_search.hpp"
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace workspace_search_artifact {
using namespace loom_ai::ports;

namespace {
constexpr auto storageDirectory = "workspace-search-artifacts";
constexpr qint64 maxStoredBytes = maxWorkspaceSearchArtifactBytes + 4096;

QJsonObject lineHit(const WorkspaceMatch& match)
{
    return {{"file", match.relativeFile}, {"line", double(match.line)}, {"sha256", QString::fromLatin1(match.sha256)},
            {"excerpt", match.excerpt}};
}

QByteArray encode(const QString& kind, const QJsonArray& hits, bool truncated, int skipped)
{
    if (hits.size() > maxWorkspaceSearchArtifactMatches) return {};
    const auto bytes = QJsonDocument(QJsonObject{{"kind", kind}, {"hits", hits}, {"truncated", truncated},
                                                 {"skipped_files", skipped}}).toJson(QJsonDocument::Compact);
    return bytes.size() <= maxWorkspaceSearchArtifactBytes ? bytes : QByteArray{};
}

bool plainPath(const QString& path, bool directory)
{
    const QFileInfo info(path);
    if (info.isSymLink() || (directory ? !info.isDir() : !info.isFile())) return false;
#ifdef Q_OS_WIN
    const auto native = QDir::toNativeSeparators(path);
    const auto attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;
#endif
    return true;
}

QJsonObject identity(const WorkspaceSearchArtifactKey& key)
{
    return {{"version", 1}, {"id", QString::fromLatin1(key.id)}, {"run_id", key.runId}, {"action_id", key.actionId},
            {"scope_sha256", QString::fromLatin1(key.scopeSha256)}, {"projection_sha256", QString::fromLatin1(key.projectionSha256)}};
}

plugin_runtime::Result<WorkspaceSearchArtifact> unavailable(plugin_runtime::ErrorCode code)
{
    return plugin_runtime::Result<WorkspaceSearchArtifact>::failure(
        plugin_runtime::makeError(code, "Workspace search artifact is unavailable"));
}
} // namespace

QByteArray body(const WorkspaceMatches& full, const WorkspaceMatches& projected)
{
    if (full.matches.size() <= projected.matches.size()) return {};
    QJsonArray hits;
    for (const auto& match : full.matches) hits.append(lineHit(match));
    return encode(QStringLiteral("literal"), hits, full.truncated, full.skippedFiles);
}

QByteArray body(WorkspaceQueryKind kind, const WorkspaceQueryResult& full, const WorkspaceQueryResult& projected)
{
    QJsonArray hits;
    if (kind == WorkspaceQueryKind::Glob) {
        if (full.paths.size() <= projected.paths.size()) return {};
        for (const auto& path : full.paths)
            hits.append(QJsonObject{{"file", path.relativeFile}, {"modified_utc_ms", double(path.modifiedUtcMilliseconds)}});
    } else {
        if (full.matches.size() <= projected.matches.size()) return {};
        for (const auto& match : full.matches) {
            auto hit = lineHit(match.match);
            hit.insert("column", match.column);
            hit.insert("length", match.length);
            hits.append(hit);
        }
    }
    return encode(kind == WorkspaceQueryKind::Glob ? QStringLiteral("glob") : QStringLiteral("regex"),
                  hits, full.truncated, full.skippedFiles);
}

void save(const QDir& journal, const WorkspaceSearchArtifactKey& key, const QByteArray& bytes)
{
    if (!validWorkspaceSearchArtifactKey(key) || bytes.isEmpty() || bytes.size() > maxWorkspaceSearchArtifactBytes) return;
    const auto payload = QJsonDocument::fromJson(bytes);
    if (!payload.isObject() || payload.toJson(QJsonDocument::Compact) != bytes) return;
    const QDir storage(journal.filePath(QString::fromLatin1(storageDirectory)));
    const auto stem = QString::fromLatin1(key.id);
    if (!journal.mkpath(QString::fromLatin1(storageDirectory)) || !plainPath(storage.absolutePath(), true) ||
        !action_journal::vacant(storage, stem)) return;
    auto record = identity(key);
    record.insert("body", payload.object());
    record.insert("sha256", QString::fromLatin1(workspaceSearchArtifactDigest(bytes)));
    const auto encoded = QJsonDocument(record).toJson(QJsonDocument::Compact);
    if (encoded.size() > maxStoredBytes) return;
    QSaveFile file(action_journal::path(storage, stem));
    file.setDirectWriteFallback(false);
    if (file.open(QIODevice::WriteOnly) && file.write(encoded) == encoded.size()) file.commit();
}

plugin_runtime::Result<WorkspaceSearchArtifact> open(const QDir& journal, const WorkspaceSearchArtifactKey& key)
{
    using plugin_runtime::ErrorCode;
    if (!validWorkspaceSearchArtifactKey(key)) return unavailable(ErrorCode::InvalidArgument);
    const QDir storage(journal.filePath(QString::fromLatin1(storageDirectory)));
    const auto filename = action_journal::path(storage, QString::fromLatin1(key.id));
    if (!plainPath(storage.absolutePath(), true) || !plainPath(filename, false)) return unavailable(ErrorCode::ConfigIo);
    QFile file(filename);
    if (!file.open(QIODevice::ReadOnly) || file.size() > maxStoredBytes) return unavailable(ErrorCode::ConfigIo);
    const auto encoded = file.read(maxStoredBytes + 1);
    if (file.error() != QFile::NoError || encoded.size() > maxStoredBytes || !file.atEnd()) return unavailable(ErrorCode::ConfigIo);
    const auto document = QJsonDocument::fromJson(encoded);
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != encoded) return unavailable(ErrorCode::AbiProtocol);
    auto record = document.object();
    const auto payload = record.take("body");
    const auto expected = record.take("sha256").toString().toLatin1();
    if (record != identity(key) || !payload.isObject() || !workspace_search::validDigest(expected))
        return unavailable(ErrorCode::AbiProtocol);
    auto bytes = QJsonDocument(payload.toObject()).toJson(QJsonDocument::Compact);
    if (bytes.size() > maxWorkspaceSearchArtifactBytes || workspaceSearchArtifactDigest(bytes) != expected)
        return unavailable(ErrorCode::AbiProtocol);
    return plugin_runtime::Result<WorkspaceSearchArtifact>::success({std::move(bytes), expected});
}
} // namespace workspace_search_artifact
