#include "action_journal.hpp"
#include "local_data_uninstall.hpp"
#include "reminders.hpp"
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QLockFile>
#include <QTemporaryDir>
#include <cstdio>
#include <stdexcept>
#include <qt_windows.h>

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
using Kind = Reminders::StoreKind;

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size());
}
QByteArray read(const QString& path)
{
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}
QString config(const QJsonObject& object)
{
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}
QString material(const QString& directory)
{
    CHECK(QDir().mkpath(directory));
    const auto file = action_journal::path(QDir(directory), action_journal::key("run", "read"));
    write(file, config({{"run", "run"}, {"action", "read"}, {"name", "read_material"}, {"status", "completed"},
        {"generation", "6b673ac2-b5ee-48ca-8998-09c3bdb8554f/1"}, {"materialId", "reference"},
        {"ownerCheckout", true}, {"harnessApproved", true}, {"snapshotSha256", QString(64, 'a')},
        {"resultSha256", QString(64, 'b')}, {"references", QJsonArray{"reference"}}}).toUtf8());
    return file;
}
void makeStore(const QString& path, Kind kind)
{
    Reminders store(path, [] { return 1800000000000LL; }, kind);
    CHECK(store.create({QString(64, 'a'), "id", "session", "提醒", "合成通知", 1800000060000LL, 0}).hasValue());
}

void instances()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto standard = temp.filePath("loom-ai-harness");
    const auto custom = temp.filePath("动作");
    const auto reminder = temp.filePath("通知");
    const auto workflow = custom + "/workflow-schedules";
    const auto recurring = custom + "/workflow-recurring-schedules";
    const auto first = material(standard);
    const auto second = material(custom);
    const auto untouched = material(temp.filePath("动作/other"));
    const auto other = custom + "/other.json";
    write(other, "foreign");
    makeStore(standard + "/reminders", Kind::Reminders);
    makeStore(reminder, Kind::Reminders);
    makeStore(workflow, Kind::WorkflowSchedules);
    makeStore(recurring, Kind::RecurringWorkflowSchedules);
    const auto instance = config({{"journalDir", custom}, {"reminderDir", reminder}});
    const auto cleanup = [&] { return loom_ai::deleteHarnessLocalData(temp.path(), {"", "{}", instance, instance}); };
    const auto intact = [&] { return QFile::exists(first) && QFile::exists(second) &&
        QFile::exists(workflow + "/store.version") && QFile::exists(reminder + "/schedules.json") &&
        !QFile::exists(standard + "/writer.lock"); };
    for (const auto& invalid : {QString("[]"), QString("{"), config({{"journalDir", "../relative"}}),
                                config({{"reminderDir", 3}}), config({{"journalDir", "C:/"}})}) {
        CHECK(!loom_ai::deleteHarnessLocalData(temp.path(), {instance, invalid}).hasValue() && intact());
    }
    for (const auto& dir : {custom, workflow, reminder, recurring}) {
        QLockFile busy(dir + "/writer.lock");
        CHECK(busy.tryLock(0));
        CHECK(!cleanup().hasValue() && intact() && busy.isLocked());
    }
    write(custom + "/writer.lock", "foreign");
    CHECK(!cleanup().hasValue() && intact() && read(custom + "/writer.lock") == "foreign");
    CHECK(QFile::remove(custom + "/writer.lock"));

    const auto snapshot = reminder + "/schedules.json";
    const auto bytes = read(snapshot);
    auto changed = bytes;
    changed.replace("session", "changed");
    CHECK(changed != bytes);
    write(snapshot, changed);
    CHECK(!cleanup().hasValue() && intact() && read(snapshot) == changed);
    write(snapshot, bytes);
    write(recurring + "/store.version", Reminders::storeVersion(Kind::Reminders));
    CHECK(!cleanup().hasValue() && intact());
    write(recurring + "/store.version", Reminders::storeVersion(Kind::RecurringWorkflowSchedules));

    const auto valid = read(second);
    write(second, "{}");
    CHECK(!cleanup().hasValue() && intact());
    write(second, valid);
    const auto wrong = custom + "/" + QString(64, 'f') + ".json";
    write(wrong, valid);
    CHECK(!cleanup().hasValue() && intact() && read(wrong) == valid);
    CHECK(QFile::remove(wrong));

    // Simulate interruption after one independently checked marker was removed.
    CHECK(QFile::remove(reminder + "/store.version"));
    CHECK(cleanup().hasValue() && cleanup().hasValue());
    CHECK(!QFile::exists(first) && !QFile::exists(second));
    for (const auto& dir : {standard + "/reminders", reminder, workflow, recurring}) {
        CHECK(!QFile::exists(dir + "/store.version") && !QFile::exists(dir + "/schedules.json"));
        CHECK(!QFile::exists(dir + "/writer.lock"));
    }
    CHECK(read(other) == "foreign" && read(untouched) == valid && QDir(custom).exists());
}

void links()
{
    QTemporaryDir temp;
    CHECK(temp.isValid());
    const auto journal = temp.filePath("loom-ai-harness");
    const auto receipt = material(journal);
    const auto original = read(receipt);
    const auto other = temp.filePath("original");
    const auto native = [](const QString& path) { return QDir::toNativeSeparators(path).toStdWString(); };
    CHECK(CreateHardLinkW(native(other).c_str(), native(receipt).c_str(), nullptr));
    const auto cleanup = [&] { return loom_ai::deleteHarnessLocalData(temp.path(), {}); };
    CHECK(!cleanup().hasValue() && read(other) == original && read(receipt) == original);
    CHECK(QFile::remove(receipt));
    if (CreateSymbolicLinkW(native(receipt).c_str(), native(other).c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        CHECK(!cleanup().hasValue() && read(other) == original);
        CHECK(DeleteFileW(native(receipt).c_str()));
    } else {
        const auto error = GetLastError();
        CHECK(error == ERROR_PRIVILEGE_NOT_HELD);
        std::fprintf(stderr, "Skipped file symlink fixture: no local privilege\n");
    }
    write(receipt, original);
    const auto nested = journal + "/workspace-read-artifacts";
    const auto target = temp.filePath("private");
    CHECK(QDir().mkpath(target));
    write(target + "/unrelated", "unrelated");
    if (CreateSymbolicLinkW(native(nested).c_str(), native(target).c_str(),
                           SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        CHECK(!cleanup().hasValue() && read(receipt) == original && read(target + "/unrelated") == "unrelated");
        CHECK(RemoveDirectoryW(native(nested).c_str()));
    } else {
        const auto error = GetLastError();
        CHECK(error == ERROR_PRIVILEGE_NOT_HELD);
        std::fprintf(stderr, "Skipped directory symlink fixture: no local privilege\n");
    }
    CHECK(cleanup().hasValue() && read(other) == original);
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    try { instances(); links(); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr, "%s\n", error.what()); return 1; }
}
