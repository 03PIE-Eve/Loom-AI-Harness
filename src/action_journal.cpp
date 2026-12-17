#include "action_journal.hpp"
#include <loom_ai/workspace_query_tool.hpp>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QUuid>
#include <QRegularExpression>
#include <QSaveFile>
#include <algorithm>
#include <filesystem>
#include <iterator>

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

/** @brief 由同一份表生成持久化状态、外部效果与脱敏错误码。待核实和拒绝披露不会混淆。 */
struct PlatformStatus {
    PlatformState state;
    const char* status;
    const char* effect;
    const char* errorCode;
};

constexpr PlatformStatus platformStatuses[] = {
    {PlatformState::Awaiting, "awaiting", "not_dispatched", ""},
    {PlatformState::Dispatching, "dispatching", "unknown", ""},
    {PlatformState::Denied, "denied", "not_dispatched", "approval_denied"},
    {PlatformState::Cancelled, "cancelled", "cancelled", "cancelled"},
    {PlatformState::Completed, "completed", "completed", ""},
    {PlatformState::Withheld, "withheld", "completed", "disclosure_withheld"},
    {PlatformState::Failed, "failed", "not_dispatched", "unavailable"},
    {PlatformState::Reconcile, "reconcile", "unknown", "unconfirmed"}
};

/** @brief 记录只包含可公开的身份、摘要和效果。整数按十进制串无损保存。 */
QJsonObject encodePlatform(const PlatformReceipt& item)
{
    const auto entry = std::find_if(std::begin(platformStatuses), std::end(platformStatuses),
                                    [&](const auto& value) { return item.state == value.state; });
    if (entry == std::end(platformStatuses)) return {};
    return {{"route", "platform"}, {"run", item.runId}, {"action", item.actionId}, {"wireCallId", item.wireCallId},
            {"name", item.name}, {"generation", item.generation}, {"capability", item.capability},
            {"version", item.version}, {"revision", QString::number(item.revision)},
            {"operation", QString::number(item.operation)}, {"status", entry->status},
            {"effect", entry->effect}, {"errorCode", entry->errorCode},
            {"inputSha256", QString::fromLatin1(item.inputSha256)}, {"resultSha256", QString::fromLatin1(item.resultSha256)}};
}

/** @brief 读取、续写及完全卸载共享这一份格式判定，拒绝非规范数字和未经识别的状态。 */
PlatformReceipt decodePlatform(const QString& stem, const QJsonObject& object)
{
    PlatformReceipt item;
    const auto value = [&](const char* field) { return object.value(field).toString(); };
    item.runId = value("run");
    item.actionId = value("action");
    item.wireCallId = value("wireCallId");
    item.name = value("name");
    item.generation = value("generation");
    item.capability = value("capability");
    item.version = value("version");
    item.revision = value("revision").toULongLong();
    item.operation = value("operation").toULongLong();
    item.inputSha256 = value("inputSha256").toLatin1();
    item.resultSha256 = value("resultSha256").toLatin1();
    static const QRegularExpression id(R"(\A[A-Za-z0-9_.-]{1,64}\z)");
    static const QRegularExpression version(R"(\A[1-9][0-9]*\.[0-9]+\.[0-9]+\z)");
    if (item.runId.trimmed().isEmpty() || item.wireCallId.trimmed().isEmpty() || item.actionId != platformAction ||
        stem != key(item.runId, item.actionId) || !item.revision || item.name != "loom_" + QString::number(item.revision) ||
        !isGeneration(item.generation) || item.generation.mid(37) != QString::number(item.revision) ||
        !id.match(item.capability).hasMatch() || !version.match(item.version).hasMatch() || !isDigest(item.inputSha256)) return {};
    const auto state = value("status");
    for (const auto& entry : platformStatuses)
        if (state == entry.status) item.state = entry.state;
    if (item.state == PlatformState::Absent) return {};
    if (item.state == PlatformState::Completed ? !isDigest(item.resultSha256) : !item.resultSha256.isEmpty()) return {};
    if ((item.state == PlatformState::Completed || item.state == PlatformState::Withheld) && !item.operation) return {};
    if ((item.state == PlatformState::Awaiting || item.state == PlatformState::Denied) && item.operation) return {};
    if (encodePlatform(item) != object) return {};
    return item;
}
}

PlatformReceipt platformReceipt(const QDir& directory, const QString& runId)
{
    const auto stem = key(runId, platformAction);
    return decodePlatform(stem, readRecord(path(directory, stem)));
}

bool commitPlatform(const QDir& directory, const PlatformReceipt& next, const PlatformReceipt* previous)
{
    const auto stem = key(next.runId, next.actionId);
    const auto filename = path(directory, stem);
    const auto record = encodePlatform(next);
    if (decodePlatform(stem, record).state == PlatformState::Absent) return false;
    if (previous) {
        if (previous->state != PlatformState::Awaiting && previous->state != PlatformState::Dispatching) return false;
        if (readRecord(filename) != encodePlatform(*previous)) return false;
    } else if (next.state != PlatformState::Awaiting || !vacant(directory, stem)) return false;
    const auto bytes = QJsonDocument(record).toJson(QJsonDocument::Compact);
    QSaveFile file(filename);
    return bytes.size() <= maxReceiptBytes && file.open(QIODevice::WriteOnly) &&
           file.write(bytes) == bytes.size() && file.commit();
}

bool validReceipt(const QString& stem, const QJsonObject& record)
{
    const auto run = record.value("run").toString();
    const auto action = record.value("action").toString();
    if (run.isEmpty() || action.isEmpty()) return false;
    const auto name = record.value("name").toString();
    if (record.value("route") == "platform")
        return decodePlatform(stem, record).state != PlatformState::Absent;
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
