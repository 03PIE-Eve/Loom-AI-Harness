#include "action_journal.hpp"
#include <loom_ai/workspace_query_tool.hpp>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QUuid>
#include <algorithm>
#include <filesystem>

namespace action_journal {
using namespace loom_ai::ports;

namespace {
QString identityKey(const QJsonArray& fields)
{
    const auto identity = QJsonDocument(fields).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}
}

QString key(const QString& runId, const QString& actionId)
{
    return identityKey({runId, actionId});
}

QString workspaceReadKey(const QString& runId)
{
    return identityKey({runId, QString{}, QStringLiteral("workspace-read")});
}

QString path(const QDir& directory, const QString& key)
{
    return directory.filePath(key + ".json");
}

bool vacant(const QDir& directory, const QString& key)
{
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path(directory, key).toStdWString(), error);
    return status.type() == std::filesystem::file_type::not_found &&
           (!error || error == std::errc::no_such_file_or_directory) && directory.exists();
}

namespace {
using Status = ActionReceiptStatus;

bool isDigest(const QByteArray& bytes)
{
    return bytes.size() == 64 && std::all_of(bytes.cbegin(), bytes.cend(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool isGeneration(const QString& value)
{
    const auto separator = value.indexOf('/');
    if (separator != 36 || value.mid(separator + 1).trimmed().isEmpty()) return false;
    const QUuid generation(value.left(separator));
    return !generation.isNull() && generation.toString(QUuid::WithoutBraces) == value.left(separator);
}

Status journalStatus(const QString& value)
{
    if (value == "awaiting") return Status::Awaiting;
    if (value == "dispatching") return Status::Dispatching;
    if (value == "completed") return Status::Completed;
    if (value == "denied") return Status::Denied;
    if (value == "cancelled") return Status::Cancelled;
    if (value == "failed" || value == "unavailable") return Status::Failed;
    return Status::Unknown;
}

ActionReceipt decode(const QJsonObject& document, const QString& runId, const QString& actionId)
{
    ActionReceipt receipt;
    receipt.status = journalStatus(document.value("status").toString());
    receipt.runId = document.value("run").toString();
    receipt.actionId = document.value("action").toString();
    receipt.toolName = document.value("name").toString();
    receipt.generation = document.value("generation").toString();
    receipt.materialId = document.value("materialId").toString();
    receipt.snapshotSha256 = document.value("snapshotSha256").toString().toLatin1();
    const auto approved = document.value("harnessApproved");
    const auto checkedOut = document.value("ownerCheckout");
    if (receipt.status == Status::Unknown || receipt.runId != runId || receipt.actionId != actionId ||
        receipt.toolName != "read_material" || !isGeneration(receipt.generation) || receipt.materialId.isEmpty() ||
        !isDigest(receipt.snapshotSha256) || !approved.isBool() || !checkedOut.isBool()) return {};
    receipt.harnessApproved = approved.toBool();
    receipt.ownerCheckout = checkedOut.toBool();
    if (receipt.ownerCheckout && !receipt.harnessApproved) return {};
    if ((receipt.status == Status::Awaiting || receipt.status == Status::Denied) && receipt.harnessApproved) return {};
    if (receipt.status == Status::Dispatching && (!receipt.harnessApproved || receipt.ownerCheckout)) return {};
    if (receipt.status == Status::Completed) {
        receipt.resultSha256 = document.value("resultSha256").toString().toLatin1();
        if (document.size() != 11 || !receipt.ownerCheckout || !isDigest(receipt.resultSha256) ||
            document.value("references").toArray() != QJsonArray{receipt.materialId}) return {};
        receipt.references.append(receipt.materialId);
    } else if (document.size() != 9) return {};
    return receipt;
}

QJsonObject readRecord(const QString& filename)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(filename.toStdWString(), error)) || error)
        return {};
    QFile file(filename);
    if (!file.open(QIODevice::ReadOnly) || file.size() > maxReceiptBytes) return {};
    const auto bytes = file.read(maxReceiptBytes + 1);
    if (file.error() != QFile::NoError || bytes.size() > maxReceiptBytes || !file.atEnd()) return {};
    const auto document = QJsonDocument::fromJson(bytes);
    // The writer uses compact QJsonDocument encoding. Reject duplicate keys
    // that Qt would otherwise collapse, along with unexpected journal formats.
    if (!document.isObject() || document.toJson(QJsonDocument::Compact) != bytes) return {};
    return document.object();
}
}

bool validReceipt(const QString& stem, const QJsonObject& record)
{
    const auto run = record.value("run").toString();
    const auto action = record.value("action").toString();
    if (run.isEmpty() || action.isEmpty()) return false;
    const auto name = record.value("name").toString();
    if (name == "read_material")
        return stem == key(run, action) && decode(record, run, action).status != Status::Unknown;

    const bool read = name == workspaceReadToolName;
    const bool pattern = name == workspaceGlobToolName || name == workspaceRegexToolName;
    if (!read && !pattern && name != workspaceSearchToolName) return false;
    const auto status = journalStatus(record.value("status").toString());
    const auto generation = record.value("generation").toString();
    const QUuid uuid(generation);
    const auto approved = record.value("harnessApproved");
    const auto checkedOut = record.value("ownerCheckout");
    if (stem != (read ? workspaceReadKey(run) : key(run, {})) || status == Status::Unknown ||
        uuid.isNull() || uuid.toString(QUuid::WithoutBraces) != generation || record.value("wireCallId").toString().trimmed().isEmpty() ||
        !approved.isBool() || !checkedOut.isBool() || (checkedOut.toBool() && !approved.toBool()) ||
        ((status == Status::Awaiting || status == Status::Denied) && approved.toBool()) ||
        (status == Status::Dispatching && (!approved.toBool() || checkedOut.toBool()))) return false;
    const auto digest = [&](const char* field) { return isDigest(record.value(field).toString().toLatin1()); };
    if (!digest(read ? "selectionSha256" : "scopeSha256") || (pattern && !digest("querySha256"))) return false;
    int fields = pattern ? 10 : 9;
    if (status == Status::Completed) {
        if (!checkedOut.toBool() || !digest("resultSha256") || (read && !digest("fileSha256"))) return false;
        fields += read ? 2 : 1;
        if (read && record.contains("artifactId")) {
            if (!digest("artifactId") || record.value("artifactWorkspace").toString().trimmed().isEmpty()) return false;
            fields += 2;
        }
    }
    return record.size() == fields;
}

ActionReceipt lookup(const QDir& directory, const QString& runId, const QString& actionId)
{
    if (runId.isEmpty() || actionId.isEmpty()) return {};
    const auto journalKey = key(runId, actionId);
    if (vacant(directory, journalKey)) {
        ActionReceipt absent;
        absent.status = Status::Absent;
        absent.runId = runId;
        absent.actionId = actionId;
        return absent;
    }
    return decode(readRecord(path(directory, journalKey)), runId, actionId);
}

bool matchesReadArtifact(const QDir& directory, const WorkspaceReadArtifactKey& artifact)
{
    if (!validWorkspaceReadArtifactKey(artifact)) return false;
    const auto record = readRecord(path(directory, workspaceReadKey(artifact.runId)));
    return record.size() == 13 && record.value("status") == "completed" &&
        record.value("name") == QLatin1String(workspaceReadToolName) &&
        record.value("run") == artifact.runId && record.value("action") == artifact.actionId &&
        !record.value("generation").toString().isEmpty() && !record.value("wireCallId").toString().isEmpty() &&
        record.value("harnessApproved").toBool() && record.value("ownerCheckout").toBool() &&
        record.value("artifactId") == QString::fromLatin1(artifact.id) &&
        record.value("artifactWorkspace") == artifact.workspaceId &&
        record.value("selectionSha256") == QString::fromLatin1(artifact.selectionSha256) &&
        record.value("resultSha256") == QString::fromLatin1(artifact.projectionSha256) &&
        record.value("fileSha256") == QString::fromLatin1(artifact.fileSha256);
}

} // namespace action_journal
