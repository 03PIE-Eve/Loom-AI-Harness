#pragma once

#include <plugin_runtime/result.hpp>
#include <QStringList>

namespace loom_ai {
plugin_runtime::Result<void> deleteHarnessLocalData(const QString& appData, const QStringList& configurations);
} // namespace loom_ai
