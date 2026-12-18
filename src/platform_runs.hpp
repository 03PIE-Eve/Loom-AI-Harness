/** @file platform_runs.hpp
 * @brief 平台路由只随可选能力桥装入，复用 Harness 的独占动作日志。
 */
#pragma once
#include <loom_ai/platform_tools.hpp>
#include <QDir>

/** @brief 子实例在父服务持有日志写锁期间发布本代运行工具。 */
plugin_runtime::Task<void> activatePlatformRuns(plugin_runtime::Context, const QDir& directory,
    plugin_runtime::ServiceRef<loom_ai::ports::PlatformToolsPort> bridge);
