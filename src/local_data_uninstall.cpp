#include "local_data_uninstall.hpp"
#include "action_journal.hpp"
#include "reminders.hpp"
#include "workspace_search_artifact.hpp"
#include <QHash>
#include <QJsonDocument>
#include <QSet>
#include <vector>
#include <plugin_runtime/module/qt_local_data_files.hpp>

namespace loom_ai {
namespace {
namespace files = plugin_runtime::module::local_data;
namespace artifacts = workspace_search_artifact;
using Store = Reminders::StoreKind;
using Handles = std::vector<files::File>;

[[noreturn]] void damaged(const QString& path)
{
    files::fail(QStringLiteral("Cannot verify Harness data or its owner: %1").arg(path));
}

QByteArray contents(const files::File& handle, const QString& path, qint64 limit)
{
    if (!handle) damaged(path);
    const auto info = files::information(handle, path, false);
    if (info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > limit) damaged(path);
    const auto bytes = files::readBytes(handle, info.nFileSizeLow, path);
    if (DWORD(bytes.size()) != info.nFileSizeLow) damaged(path);
    return bytes;
}

// FindFirstFile does not follow child links. Unlike QDir::entryList it also
// distinguishes an enumeration error from a directory with no matches.
struct FindCloser { void operator()(void* handle) const { FindClose(handle); } };

template<class Verify>
void collect(const QString& directory, qint64 limit, Handles& handles, Verify verify)
{
    static const QRegularExpression pattern(QStringLiteral("\\A([0-9a-f]{64})\\.json\\z"));
    const auto filter = QDir::toNativeSeparators(QDir(directory).filePath("*.json")).toStdWString();
    WIN32_FIND_DATAW entry{};
    const auto first = FindFirstFileW(filter.c_str(), &entry);
    if (first == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return;
        damaged(directory);
    }
    std::unique_ptr<void, FindCloser> cursor(first);
    do {
        const auto name = QString::fromWCharArray(entry.cFileName);
        const auto match = pattern.match(name);
        if (!match.hasMatch()) continue;
        const auto path = QDir(directory).filePath(name);
        auto handle = files::openFile(path, true);
        const auto bytes = contents(handle, path, limit);
        const auto doc = QJsonDocument::fromJson(bytes);
        if (!doc.isObject() || doc.toJson(QJsonDocument::Compact) != bytes ||
            !verify(match.captured(1), doc.object())) damaged(path);
        handles.emplace_back(std::move(handle));
    } while (FindNextFileW(cursor.get(), &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) damaged(directory);
}

class Removal {
public:
    void add(const QString& path, const QString& reminder)
    {
        const auto journal = files::fixedDrivePath(path);
        if (pins_.hold(journal) && !journals_.contains(journal)) {
            lock(journal);
            journals_.insert(journal);
            QHash<QString, QJsonObject> receipts;
            collect(journal, action_journal::maxReceiptBytes, receipts_, [&](const QString& stem, const QJsonObject& doc) {
                if (!action_journal::validReceipt(stem, doc)) return false;
                if (doc.value("status") == "completed" && doc.value("name") != "read_material" && !doc.contains("route"))
                    receipts.insert(stem, doc);
                return true;
            });
            for (const auto* storage : {&artifacts::readStorage, &artifacts::searchStorage}) {
                const auto directory = QDir(journal).filePath(QString::fromLatin1(storage->directory));
                if (!pins_.hold(directory)) continue;
                collect(directory, storage->maxStoredBytes, artifacts_, [&](const QString& stem, const QJsonObject& doc) {
                    const auto run = doc.value("run_id").toString();
                    const auto key = storage == &artifacts::readStorage ? action_journal::workspaceReadKey(run)
                                                                        : action_journal::key(run, {});
                    return artifacts::matchesReceipt(*storage, stem, doc, receipts.value(key));
                });
            }
            scheduler(QDir(journal).filePath("workflow-schedules"), Store::WorkflowSchedules);
            scheduler(QDir(journal).filePath("workflow-recurring-schedules"), Store::RecurringWorkflowSchedules);
        }
        scheduler(reminder, Store::Reminders);
    }

    void commit()
    {
        for (auto& file : artifacts_) files::requestDisposition(file);
        for (auto& file : receipts_) files::requestDisposition(file);
        for (auto& file : schedules_) files::requestDisposition(file);
    }

private:
    void lock(const QString& directory)
    {
        // Do not let QLockFile remove a pre-existing or stale foreign lock.
        // CREATE_NEW reserves the writer name while preflight and deletion run.
        const auto path = QDir::toNativeSeparators(QDir(directory).filePath("writer.lock")).toStdWString();
        const auto marker = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                        FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (marker == INVALID_HANDLE_VALUE)
            files::fail(QStringLiteral("Cannot reserve Harness writer.lock: %1").arg(directory));
        files::File held(marker);
        locks_.emplace_back(std::move(held));
    }

    void scheduler(const QString& path, Store kind)
    {
        const auto directory = files::fixedDrivePath(path);
        if (!pins_.hold(directory)) return;
        if (stores_.contains(directory)) {
            if (stores_.value(directory) != kind) damaged(directory);
            return;
        }
        stores_.insert(directory, kind);
        lock(directory);
        const auto version = QDir(directory).filePath("store.version");
        const auto snapshot = QDir(directory).filePath("schedules.json");
        auto marker = files::openFile(version, true);
        auto data = files::openFile(snapshot, true);
        if (!marker && !data) return;
        if (marker && contents(marker, version, 64) != Reminders::storeVersion(kind)) damaged(version);
        if (!Reminders::validSnapshot(contents(data, snapshot, Reminders::maxSnapshotBytes))) damaged(snapshot);
        // A bare marker such as "1\n" cannot prove ownership. Restore accepts
        // an independently valid snapshot if a prior attempt removed the marker.
        if (marker) schedules_.emplace_back(std::move(marker));
        schedules_.emplace_back(std::move(data));
    }

    files::DirectoryPins pins_;
    QSet<QString> journals_;
    QHash<QString, Store> stores_;
    Handles locks_, artifacts_, receipts_, schedules_;
};
} // namespace

plugin_runtime::Result<void> deleteHarnessLocalData(const QString& appData, const QStringList& configurations)
{
    using Result = plugin_runtime::Result<void>;
    try {
        if (appData.isEmpty()) files::fail(QStringLiteral("Application data directory unavailable"));
        const auto fallback = QDir(appData).filePath("loom-ai-harness");
        Removal removal;
        removal.add(fallback, QDir(fallback).filePath("reminders"));
        for (const auto& config : configurations) {
            if (config.trimmed().isEmpty()) continue;
            const auto doc = QJsonDocument::fromJson(config.toUtf8());
            if (!doc.isObject()) files::fail(QStringLiteral("Invalid Harness instance configuration"));
            const auto path = [&](const QString& key, const QString& defaultPath) {
                const auto value = doc.object().value(key);
                return value.isUndefined() ? defaultPath : files::fixedDrivePath(value.toString());
            };
            const auto journal = path("journalDir", fallback);
            removal.add(journal, path("reminderDir", QDir(journal).filePath("reminders")));
        }
        removal.commit();
        return Result::success();
    } catch (const std::exception& error) {
        return Result::failure(plugin_runtime::makeError(plugin_runtime::ErrorCode::ConfigIo, error.what()));
    }
}
} // namespace loom_ai
