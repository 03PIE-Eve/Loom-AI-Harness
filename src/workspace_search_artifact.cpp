#include "workspace_search_artifact.hpp"
#include "action_journal.hpp"
#include "workspace_search.hpp"
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTextCodec>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace workspace_search_artifact {
using namespace loom_ai::ports;
using plugin_runtime::ErrorCode;
using plugin_runtime::Result;

const ArtifactStorage searchStorage{"workspace-search-artifacts", maxWorkspaceSearchArtifactBytes + 4096,
                                        "Workspace search artifact is unavailable"};

constexpr qint64 base64Length(qint64 bytes)
{
    return ((bytes + 2) / 3) * 4;
}

const ArtifactStorage readStorage{"workspace-read-artifacts", base64Length(maxWorkspaceReadArtifactBytes) + 4096,
                                      "Workspace read artifact is unavailable"};

namespace {
Result<WorkspaceSearchArtifact> decode(const WorkspaceSearchArtifactKey&, QJsonObject);
Result<WorkspaceReadArtifact> decode(const WorkspaceReadArtifactKey&, QJsonObject);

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

template<typename T>
Result<T> unavailable(const ArtifactStorage& storage, ErrorCode code)
{
    return Result<T>::failure(plugin_runtime::makeError(code, storage.unavailableMessage));
}

bool saveRecord(const QDir& journal, const ArtifactStorage& config, const QByteArray& id, const QJsonObject& record)
{
    const auto encoded = QJsonDocument(record).toJson(QJsonDocument::Compact);
    if (encoded.size() > config.maxStoredBytes) return false;
    const auto directory = QString::fromLatin1(config.directory);
    const QDir storage(journal.filePath(directory));
    const auto stem = QString::fromLatin1(id);
    if (!journal.mkpath(directory) || !plainPath(storage.absolutePath(), true) || !action_journal::vacant(storage, stem))
        return false;
    QSaveFile file(action_journal::path(storage, stem));
    file.setDirectWriteFallback(false);
    return file.open(QIODevice::WriteOnly) && file.write(encoded) == encoded.size() && file.commit();
}

Result<QJsonObject> openRecord(const QDir& journal, const ArtifactStorage& config, const QByteArray& id)
{
    const QDir storage(journal.filePath(QString::fromLatin1(config.directory)));
    const auto filename = action_journal::path(storage, QString::fromLatin1(id));
    if (!plainPath(storage.absolutePath(), true) || !plainPath(filename, false))
        return unavailable<QJsonObject>(config, ErrorCode::ConfigIo);
    QFile file(filename);
    if (!file.open(QIODevice::ReadOnly) || file.size() > config.maxStoredBytes)
        return unavailable<QJsonObject>(config, ErrorCode::ConfigIo);
    const auto encoded = file.read(config.maxStoredBytes + 1);
    if (file.error() != QFile::NoError || encoded.size() > config.maxStoredBytes || !file.atEnd())
        return unavailable<QJsonObject>(config, ErrorCode::ConfigIo);
    const auto document = QJsonDocument::fromJson(encoded);
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != encoded)
        return unavailable<QJsonObject>(config, ErrorCode::AbiProtocol);
    return Result<QJsonObject>::success(document.object());
}

QJsonObject identity(const WorkspaceSearchArtifactKey& key)
{
    return {{"version", 1}, {"id", QString::fromLatin1(key.id)}, {"run_id", key.runId}, {"action_id", key.actionId},
            {"scope_sha256", QString::fromLatin1(key.scopeSha256)}, {"projection_sha256", QString::fromLatin1(key.projectionSha256)}};
}

QJsonObject identity(const WorkspaceReadArtifactKey& key)
{
    return {{"version", 1}, {"id", QString::fromLatin1(key.id)}, {"workspace_id", key.workspaceId},
            {"run_id", key.runId}, {"action_id", key.actionId}, {"selection_sha256", QString::fromLatin1(key.selectionSha256)},
            {"projection_sha256", QString::fromLatin1(key.projectionSha256)}, {"file_sha256", QString::fromLatin1(key.fileSha256)}};
}

bool validReadSnapshot(const QByteArray& bytes, const QByteArray& digest)
{
    if (bytes.size() > maxWorkspaceReadArtifactBytes || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != digest)
        return false;
    QTextCodec::ConverterState state;
    const auto text = QTextCodec::codecForName("UTF-8")->toUnicode(bytes.constData(), bytes.size(), &state);
    return !state.invalidChars && !state.remainingChars && !text.contains(QChar::Null);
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
    auto record = identity(key);
    record.insert("body", payload.object());
    record.insert("sha256", QString::fromLatin1(workspaceSearchArtifactDigest(bytes)));
    saveRecord(journal, searchStorage, key.id, record);
}

plugin_runtime::Result<WorkspaceSearchArtifact> open(const QDir& journal, const WorkspaceSearchArtifactKey& key)
{
    if (!validWorkspaceSearchArtifactKey(key)) return unavailable<WorkspaceSearchArtifact>(searchStorage, ErrorCode::InvalidArgument);
    auto opened = openRecord(journal, searchStorage, key.id);
    if (!opened.hasValue()) return Result<WorkspaceSearchArtifact>::failure(opened.error());
    return decode(key, std::move(opened.value()));
}

namespace {
Result<WorkspaceSearchArtifact> decode(const WorkspaceSearchArtifactKey& key, QJsonObject record)
{
    const auto payload = record.take("body");
    const auto expected = record.take("sha256").toString().toLatin1();
    if (record != identity(key) || !payload.isObject() || !workspace_search::validDigest(expected))
        return unavailable<WorkspaceSearchArtifact>(searchStorage, ErrorCode::AbiProtocol);
    auto bytes = QJsonDocument(payload.toObject()).toJson(QJsonDocument::Compact);
    if (bytes.size() > maxWorkspaceSearchArtifactBytes || workspaceSearchArtifactDigest(bytes) != expected)
        return unavailable<WorkspaceSearchArtifact>(searchStorage, ErrorCode::AbiProtocol);
    return Result<WorkspaceSearchArtifact>::success({std::move(bytes), expected});
}
} // namespace

bool save(const QDir& journal, const WorkspaceReadArtifactKey& key, const QByteArray& utf8)
{
    if (!validWorkspaceReadArtifactKey(key) || !plainPath(journal.absolutePath(), true) || !validReadSnapshot(utf8, key.fileSha256))
        return false;
    auto record = identity(key);
    record.insert("byte_length", utf8.size());
    record.insert("utf8_base64", QString::fromLatin1(utf8.toBase64()));
    return saveRecord(journal, readStorage, key.id, record);
}

Result<WorkspaceReadArtifact> open(const QDir& journal, const WorkspaceReadArtifactKey& key)
{
    if (!validWorkspaceReadArtifactKey(key)) return unavailable<WorkspaceReadArtifact>(readStorage, ErrorCode::InvalidArgument);
    if (!plainPath(journal.absolutePath(), true)) return unavailable<WorkspaceReadArtifact>(readStorage, ErrorCode::ConfigIo);
    auto opened = openRecord(journal, readStorage, key.id);
    if (!opened.hasValue()) return Result<WorkspaceReadArtifact>::failure(opened.error());
    return decode(key, std::move(opened.value()));
}

namespace {
Result<WorkspaceReadArtifact> decode(const WorkspaceReadArtifactKey& key, QJsonObject record)
{
    const auto length = record.take("byte_length").toInt(-1);
    const auto payload = record.take("utf8_base64");
    if (record != identity(key) || length < 0 || length > maxWorkspaceReadArtifactBytes || !payload.isString())
        return unavailable<WorkspaceReadArtifact>(readStorage, ErrorCode::AbiProtocol);
    const auto encoded = payload.toString().toLatin1();
    if (encoded.size() != base64Length(length)) return unavailable<WorkspaceReadArtifact>(readStorage, ErrorCode::AbiProtocol);
    auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.size() != length || decoded.decoded.toBase64() != encoded || !validReadSnapshot(decoded.decoded, key.fileSha256))
        return unavailable<WorkspaceReadArtifact>(readStorage, ErrorCode::AbiProtocol);
    return Result<WorkspaceReadArtifact>::success({std::move(decoded.decoded)});
}
} // namespace

bool matchesReceipt(const ArtifactStorage& storage, const QString& stem, const QJsonObject& record,
                    const QJsonObject& receipt)
{
    const auto run = receipt.value("run").toString();
    const auto action = receipt.value("action").toString();
    const auto projection = receipt.value("resultSha256").toString().toLatin1();
    if (receipt.value("status") != "completed") return false;
    if (&storage == &readStorage) {
        const WorkspaceReadArtifactKey key{stem.toLatin1(), receipt.value("artifactWorkspace").toString(), run, action,
            receipt.value("selectionSha256").toString().toLatin1(), projection, receipt.value("fileSha256").toString().toLatin1()};
        return receipt.value("artifactId") == stem && validWorkspaceReadArtifactKey(key) && decode(key, record).hasValue();
    }
    const WorkspaceSearchArtifactKey key{stem.toLatin1(), run, action, receipt.value("scopeSha256").toString().toLatin1(), projection};
    const auto name = receipt.value("name").toString();
    const auto kind = name == workspaceSearchToolName ? "literal" : name == workspaceGlobToolName ? "glob" : "regex";
    return &storage == &searchStorage && validWorkspaceSearchArtifactKey(key) &&
           record.value("body").toObject().value("kind") == kind && decode(key, record).hasValue();
}

void discard(const QDir& journal, const WorkspaceReadArtifactKey& key)
{
    if (!open(journal, key).hasValue()) return;
    const QDir storage(journal.filePath(QString::fromLatin1(readStorage.directory)));
    const auto filename = action_journal::path(storage, QString::fromLatin1(key.id));
    if (plainPath(storage.absolutePath(), true) && plainPath(filename, false)) QFile::remove(filename);
}
} // namespace workspace_search_artifact
