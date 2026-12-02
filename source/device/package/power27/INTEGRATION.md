# 指定测试包之后的集成清单

**本清单尚未执行。** 等待人类明确给出包名/路径/固定身份后，才从该包创建独立测试副本。
当前源码分支不选择GPU/Wi-Fi/旧CPU包、不修改其构建文件，不预先运行编译或测试器。

## 输入与源码

1. 固定指定包的source commits、工具链、archive/addon/plugin、kernel/boot/payload SHA、验收结论、Data方式和容量/代际。
   原包只读保存；独立副本保留全部GPU、Wi-Fi、音频、触摸、多核、USB和菜单配套。
2. 按源码提交顺序迁入 `sources/power27`。默认关闭；先只启用gauge与MCA读取。
   当前branch中的 `NpChargePolicy` 没有执行后端，不随读取开关开启快充。
3. 由指定包现有资源管理者填充 `NpBoardResources`：非撤销lease、独占GPII、共享GCC/ICC引用、SID0xb6实际DMA范围、统一SMEM锁、IPCC doorbell、连续单调时钟。
   `np_board_prepare` 仅绑定回调，不做硬件初始化；`np_power27_bind` 在启动前单次调用。
   若指定包根本没有统一资源管理者，先补真实共享所有权实现，不能填永远成功的stub。
4. SOCCP启动和bootloader交还由现有平台负责。若同edge已有UCSI/PMIC owner，复用其分发器，向runtime交付有transport epoch的消息；禁止双实例。
   对初次未ready/部分attach失败，当前板级层不盲目重试，保留未知；集成caller须在远端与资源ready后启动，另核受控恢复。

## 构建与ABI

- 保留指定包Format2配方/构建器。核心C：Measurements、Mca、Charge、Sc8585；平台C：Gpi、GaugeBus、Soccp、Board；平台C++：Runtime、BatteryService。
- `vendor/qcom` 用于独占SOCCP实现；若已有同名符号/dispatcher，只择取本地hardening到现有核心或做组件级隔离，禁止重复定义。
- include路径为 `include/`、`vendor/qcom/`。平台源码按目标XNU原生编译记录/`KERNEL`和arm64e配置；不链接旧16/17对象。
- 真实native父类为 `IOPMPowerSource`，不是AppleSmartBattery私有父类。核目标C++/PAC、构造析构、元类、IOService PM方法与属性类型；本轮只按已保存XNU12377头文件核了声明。
- 遵循指定包late类注册机制：只对服务对象移除自动 `__mod_init_func`，导出其真实静态初始化符号，`preModLoad/postModLoad`单次串行调用。
  检查最终对象的符号实际名称，不依赖源码文件名猜编译器输出。不能同时自动与手动注册。
- 现有late caller在平台、IOKit和资源管理者ready后调用 `nezha_power27_start`。本轮没有修改caller、archive列表或DTS。
- 电源服务自身已实现PMinit/joinPMtree/registerPowerDriver、setPowerState和systemWillShutdown。转换由worker确认；正常shutdown不请求PSCI或另造远程复位。
  不把函数存在当作实机睡眠通过；核指定包power-plane、父资源顺序、PM失败/超时行为与已有正常关机链。
- 强制完整严格预链接/签名/信任检查，零缺项和实际类/引用资格；不继承上游profile的allow-missing。
- 当前读数服务不需要新增Apple用户态addon。若健康设置依赖Apple私有消费者，另行核定接口，不伪造机型/电池身份。
- 无新增用户态控制通道；将只读诊断接入包中已有USB provider/日志，沿原协议与队列，不再造USB工具。

## 设备描述、开关和回退

QUP1/GPI坐标低于16MiB，不能机械添加 `unixnu,adt-name` 把它们放进导出器不支持的窗口。
按指定包现有MMIO资源描述/授权方式接入，真实FDT和DTS对照；不改其它组件资源。

唯一准备的参数为 `nezha-power=1`，新增含分隔符约14B。历史包曾有997B参数，**不能直接追加**。
必须按指定包实际命令行逐字节检查1000B上限，使用其配置机制合并冗余参数或给出明确方案，不能截断。
默认关闭/移除本轮归档与caller即源码回退。硬件quarantine后不热切换重试；保留状态，按获授权的正常退出和完整保护后验恢复。

## 编译后与实机验收

| 层次 | 方法 | 要取得的证据 |
| --- | --- | --- |
| 离线核心 | 将 `tests/core_cases.c`、`tests/transport_cases.c` 分别接现有host runner；按包运行适用sanitizer | 单位、无效值、epoch/sequence、通知、intent拥塞、损坏SMEM与保护动作预期 |
| 原生资格 | 实际编译、符号/元类/PAC、严格prelink、镜像身份核验 | 不是仅源码静态一致 |
| 初次读取 | 原始BQ/MCA包→解码→IORegistry→状态栏/锁屏/设置 | 电量/供电/充电随插拔与刷新变化；未知/过期撤销 |
| 普通充电 | 原厂默认/已验证控制下输入、电池电流与SOC/charge counter趋势 | 区分外接供电、净充入和系统负载；不凭充电图标通过 |
| 生命周期 | 屏亮/屏灭、休眠/唤醒、拔插、远端恢复、正常关机 | lease、DMA停止、PM确认、重连重读与机器返回Android |
| 共存 | 原包已支持GPU/Wi-Fi/音频/USB负载 | 不抢票据、SMEM edge、DMA或角色，温控正常 |
| 快充 | 完成FAST-CHARGE.md缺项后逐级验证 | 认证、能力、保护、软启动、调节、故障降档和实际曲线 |

没有新增手机权限。上机另核最新窗口、指定设备、唯一采集器及当前保护流程；只读采集不能抢另一会话窗口。
保护Android/root/GPT/启动链、17文件、27只读根、generation1持久Data和实际映射；不得清Data、改代际、校准或刷分区。
最终区分保留诊断、升级电源子系统基线和合主包。结果由人类转交原主聊天审查合入。
