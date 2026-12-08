# 日历提醒的所有权和时区

固定间隔依赖 UTC 毫秒差，无法表示夏令时切换后的同一本地时刻。Harness 0.4 把日历规则及展开结果交给已有 Reminders 所有者。子 Runtime 以两个契约发布同一个实例。计时器、互斥锁、原子提交、会话隔离、收据与退役流程各只有一处。创建日历时输入的时间戳和间隔均为零，由所属时区决定第一个未来时刻。

## 方言与依赖

dsh 的每日、每周规则使用民用时间，Cron 使用五个数字字段，顺序为分、时、日、月、周。支持列表、闭区间、通配符和区间或通配符上的正步长，周日可写 0 或 7。如果日和周字段均未以星号开头，两者任一匹配即可，其余情况两者同时匹配。每月 31 日跳过小月，2 月 29 日遵循公历闰年。契约的每日及每周精确到分，每周的第 0 位表示周一。[dsh 调度设计](https://github.com/deepseek-ai/deepseek-harness/blob/687f282e8625c6b8d11ff58211a90524be2e4317/docs/subsystems/schedule.md)

复用 Apache-2.0 的 supertinycron，固定 cd1a408cfbcd539a7696d2985ee1cc9b81b5207e。它继承 ccronexpr，公开解析后的年月日、星期、时分位图。适配层限制输入为 dsh 方言，由上游解析和展开区间、列表与步长。croncpp 的本地时间依赖进程时区，两款库的原生枚举均通过 C 运行时处理日期，无法直接表示每条规则指定的 IANA 时区和重复时刻选择。Harness 从展开后的候选民用日期和分钟通过 Qt 解析 UTC，可覆盖非闰世纪和远期日期。依赖只编译进 Harness。[上游解析器](https://github.com/exander77/supertinycron/tree/cd1a408cfbcd539a7696d2985ee1cc9b81b5207e) · [许可证](https://github.com/exander77/supertinycron/blob/cd1a408cfbcd539a7696d2985ee1cc9b81b5207e/LICENSE.txt) · [croncpp](https://github.com/mariusbancila/croncpp)

## 时钟与恢复

每条规则保存 IANA 时区。候选本地时间必须能从实际 UTC 偏移量往返还原；空洞跳过，重叠时选最早的 UTC。恢复时先保留已落盘的待确认时刻；若仅有逾期的下一时刻，则从当前时钟逆向查找最近到期，单次事务冻结这一时刻并计算下一时刻。UTC 毫秒和计划 ID 共同标识一次投递。回拨、编辑系统时区或重新挂载均保留已经冻结的标识。

存量记录继续使用快照格式 1，单纯读取或重复创建不会升级。含日历规则时采用格式 2，新增的 calendar 字段和原状态在同一摘要和 QSaveFile 提交中。1.9 消费者可以通过原有 list、cancel、acknowledge 接收和操作日历条目，其 interval 为零。1.10 列表同时返回规则。0.3 Harness 遇到格式 2 会拒绝读取，降级需另行恢复升级前的目录备份。规则对象及展开结果只驻留于 Harness；提醒正文和投递均不经过模型。

## 阶段验证

使用独立安装的 Contracts 1.10 和 MSVC Release 预设，动作收据、已有提醒、日历提醒三组测试全部通过。日历测试包含纽约 1 小时和豪勋爵岛 30 分钟重叠、春季空洞、月末、2096 到 2104 跨世纪闰日、Cron 日与周的组合规则，以及损坏快照、跨 scope、旧端口确认和重启补发。时区可用性取决于已安装的 Qt 后端。Windows x64 的 0.4.0 候选包 SHA-256 为 `c2f3915f280ba3d06bc7e044d433be161b2fa18a445267ed7c5c5efe3df4029b`。
