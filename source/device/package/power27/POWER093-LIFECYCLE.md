# 093：让公开入口和插拔生命周期接到原厂状态机

092 在113以固定 `nezha-power=12` 一次临时启动后，USB 正常、原生内核运行，但电源 provider9 持续返回 pv0。实际板级 `nezha_power27_probe` 的允许列表仍只到11，12在创建bootstrap线程前直接返回，因此没有电源worker或日志。092的内部Runtime测试绕过了这个公开入口，不能证明整条驱动已启动。该轮已通过一次正常XNU关机返回安卓/root，目标映射/pin、17原135168字节头、27 generation1和采集器3108退出后释放。

093把12接入同一公开入口。标准控制检查现在直接提取生产bootstrap和probe的完整函数，执行mode12、旧模式、无效0/13和重复调用；确认仅一个bootstrap/worker、FFC、ADC4、stock_current和stock_continuous实际传给板级绑定。

继续运行原worker发现三个生命周期缺口，并在责任层修复：

- 普通SDP/CDP在PM恢复后被原“只有mode5接受type1/2”的重入条件挡住，保留了已交还的100mA输入票。mode12恢复现在接受同一原厂SDP500/800、CDP900/900路径。
- 新源直接报告原定义type12时，认证执行器只接受10/11。现在12也走完整电池/适配器HMAC和原认证报告；该类型本身不授予启泵许可。
- 拔掉适配器后，旧PPS退出仍要求online才能回5V；旧输入暂停也要求原attachment，快速重插会卡在旧资源清理。现在真实offline、停泵和新鲜PMIC/CP低VBUS先进入两组新回读，确认合同消失再恢复原模式/主输入。既有解除暂停写仍需真实ACK和两个新样本；快速重插只完成旧清理，新启泵仍走新连接的完整认证和原资格。

板级寄存器恢复继续读回停泵、ADC配置和VBUS，只在实际<=5.5V时恢复本方原模式/保护；启动新模式保持原4.5..5.5V入口。不得把0V当作5V成功回执。回5V、退出和断开确认均使用两个更新过的PMIC/CP样本。

来源：本机OS4 `mca_strategy_quickchg.ko` SHA `7f0577b81b821d1ff537aad129b4bc127a991a12ceee0f0cb11c700169555239` 的process_event停泵与stop_charging清合同/退票路径、本机原DTS，以及现有Buck/Control/Auth/GaugeBus/Runtime。没有新增worker、传输或trace。最新已fetch UniXNU `bba3b57879e94e5ec1632daafb74cbcab8af49a5` 和myron-next `f1a1bfe561226dbb48e2904e0a2e74c67d2485ed`，现有sheng/pandora/cas电池或框架组件没有可直接替换本机OS4完整充电生命周期的实现；运行底包继续固定GPU015。

受影响的172项ASan/UBSan检查通过：19个真实Runtime场景含新增8项DCP/SDP/CDP PM、原type12首次认证、长断开、快速拔插、携普通票再断开、普通源重连；公开bootstrap17、原Runtime18、原控制58、重入18、认证执行25、实际寄存器启动/恢复17。日志满/关闭不参与mode12充电许可，原热票/认证/3秒新鲜度、未知效果保留、16秒drain/20秒PM和正常XNU关机保持。原生构建和093真机尚待，不据电脑结果称原厂快充或90W完成。

人类最新要求无人值守、不再询问。上机继续文件排队，先做现有113电脑USB普通充电、持续控制和原PM观察；充电器换线、息屏及其他人工测试后移。所有本机输入、输出和试验包直接使用I盘或物理VHDX在I盘的Ubuntu路径。
