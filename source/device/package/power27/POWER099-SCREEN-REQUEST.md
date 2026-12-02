# POWER099：真实息屏请求与原厂动态热票

基线：098 `7c0c832960111ef875533327643c00257ad2e17a`。098整体快充持平失败，人类仍报告前期归零/慢/峰低；启泵26.176秒相对097的56.336秒有分项进步。70条T3 screen_valid/on全1/1，最后DCS brightness缓存不随系统息屏，因此098的SIC数学过但实际screen0分支未执行。

本次只补原系统到真实显示电源完成的链：

1. 固定iPhone14,4/24A446的原family request12 handler检查对象byte0x8c。按原Apple platform PMinit前的admission初始化开启，在stop/free撤销。
2. 原slot241→action365→既有eventsource消费→apply375更新requested。新增类型明确的slot315/I​​OReturn回调（原PAC diversity0xb6af、379slot和实例extent保持），把原desired传给IOKit changePowerStateToPriv，不另建消费者或用户态off标志。
3. IOKit setPowerState在原display workloop中提交给现有backlight/DSI workloop。使用原DCS51 normal brightness0息屏，保存真实用户亮度以供on恢复；只在DCS实际完成、当前sequence相同才ack。真实硬件失败保原powered，screen未知，不伪造成功。
4. 实际DCS完成后用原apply375的powered-only request，通知原PM ack。screen getter同时验证本轮完成、原admission、pending0、requested==powered==完成状态和息屏brightness0。亮度0但系统on仍为亮屏，queued不能当off。
5. 现有power worker从该display getter取得真实screen_state，再沿098原thermald update_sic_algo_info动态min/max及原温度/外部Min计算限流。认证、PPS数学/步长、CP模式/保护、启动双主输入双电压、16秒drain、持续生命周期和16MiB日志保持。

逻辑来源：原24A446 Apple display request/PM/apply与platform初始化仅本地指令参考；framebuffer/IOKit workloop生命周期来自固定GOP/sheng27；物理DCS来自nezha原DT/SM8850已验背光传输；动态SIC来自实际OS4 mi_thermald完整函数，未改温度公式。开工fetch UniXNU/main563595abedfdfa413ad583b66b6176d82007e633与myron-next f1a1bfe561226dbb48e2904e0a2e74c67d2485ed，pandora/Pagani/fairlady/cas/umi原接口已核，没有现成nezha27完整息屏热票桥。

验证：actual power bridge从本次生产方法提取执行20ASan/UBSan场景，覆盖off/on硬件延迟、保存亮度、快速反向请求、PM合并、热票5A→动态12.4A→亮屏5A、原门槛未知、传输拒绝/失败/超时、stop与已派发timer在stop后进入service。原request gate/action/apply38机器指令场景通过（PAC在模拟器隔离，不算目标资格）；19个当前realworker回归通过，原控制核心和Runtime字节未变。完整Mac目标/原PAC/源图/strict/单八核与新iOS180秒仍待。不将host测试当90W实机完成；不重采097已完整原厂安卓。

2026-11-19接续核对：再次fetch UniXNU/main519d80242a5028ee123447b01bc3b809baed565f与myron-next f1a1bfe；新上游仅GPU/runtime/文档改动，不改变固定GPU015构建输入。IOServicePM原实现明确接受setPowerState调用中到达的ACK；匹配服务引用有保留语义。补stop后回调退出，避免它重新打开DSI并发送启动亮度。新20场景终态和原379slots/0x1dd8实例/全部原target绑定保持已核；目标和真机资格分别记录。

实时接续：`/mnt/i/Code/UniXNU-nezha/docs/IOS27-POWER-STATUS.md`。原始098、原厂097和Apple输入不进源码库或CI。修改仅本次独立树，目标GPU015/主包不变。
