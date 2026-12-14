#include "service.hpp"
#include "local_data_uninstall.hpp"
#include <plugin_runtime/module/qt_plugin.hpp>
#include <QStandardPaths>

class HarnessInstance final : public QObject, public plugin_runtime::module::IQtInstanceV1 {
    Q_OBJECT
    Q_INTERFACES(plugin_runtime::module::IQtInstanceV1)
public:
    plugin_runtime::Task<void> activate(plugin_runtime::Context context) override
    {
        return activateHarness(std::move(context));
    }
};

class HarnessFactory final : public QObject, public plugin_runtime::module::IQtPluginV1,
                             public plugin_runtime::module::IQtPluginDataUninstallV1 {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.pluginruntime.IQtPluginV1/1.0" FILE "plugin_runtime_plugin_metadata.json")
    Q_INTERFACES(plugin_runtime::module::IQtPluginV1 plugin_runtime::module::IQtPluginDataUninstallV1)
public:
    QStringList pluginIds() const override { return {QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID)}; }
    QObject* create(const QString& id) override
    {
        return id == QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID) ? new HarnessInstance : nullptr;
    }
    plugin_runtime::Result<void> deleteLocalData(const QString& id, const QStringList& configurations) override
    {
        if (id != QStringLiteral(PLUGIN_RUNTIME_QT_UI_PLUGIN_ID))
            return plugin_runtime::Result<void>::failure(plugin_runtime::makeError(
                plugin_runtime::ErrorCode::ConfigInvalid, "Wrong plugin ID for Harness data removal"));
        return loom_ai::deleteHarnessLocalData(
            QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation), configurations);
    }
};
#include "plugin.moc"
