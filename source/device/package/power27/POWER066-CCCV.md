# 066：原厂 CC/CV 与有界日志收尾

065 原装充电器现场已覆盖一次真实启泵、约60秒运行、58次启泵后看门狗刷新，停止CP访问8.248秒后的首WD_TIMEOUT/enable0/switching0/ADC_EN清除，以及5V/原模式恢复。保存文件CRC和条数通过，但两小时现场到1MiB容量、drop1且缺S1。对应原始证据在本机run-charger-local-002，完整90W未验。

066 在已固定065代码上增加 `nezha-power=8`：原N0 ATL正常温区曲线、CC/CV阶段、20mV单位调压，由原MCA单worker串行提交。只有新APDO和两组新PMIC/SC8585电压确认后才更新已确认目标。PPS请求仍2A，主充电FCC仍500mA；实际电池电流与原JEITA最大值取小、软件上限4000mA。300秒原控制期限到期或认证/热/输入故障按原停泵、ADC退出、100mA、5V和mode恢复路径处理。原mode7继续60秒/8秒关断实验。mode8的SOC不代替原充满/回充投票，允许高电量正常进入CV；FFC、原厂高电流合票及90W阶段仍待。

日志仍独占原Data的1MiB文件，普通采样到限后为实际S1预留1024B并继续等待现有stop，随后写CRC footer。capped期间mode6/7/8终止本方控制，mode5保持已验正常策略；丢失记录和覆盖时段如实声明。未增加trace系统、原采样/10秒持久日志频率和USB接口保持。

来源：实际N0 FDT的有线 `mca_strategy_quick_charge` 节点、同版OS4 `mca_strategy_quickchg.ko` 的select_stage和regulation ARM64指令。原模块SHA7f0577b81b821d1ff537aad129b4bc127a991a12ceee0f0cb11c700169555239只留本地。当前公开framework d8210e0与myron-next f1a1bfe已fetch；pandora/Pagani/fairlady/cas/umi没有可直接替代本机SC8585完整CC/CV的实现。继续沿固定GPU015框架，不混入新框架行为。

电脑对照188个原模块调压场景全部匹配（包括CC/CV、20/40/80mV、末段CV固定20mV、PPS类型12补偿、最大100mV降压和计时），原stage8例、7温区迟滞/源变化重置、15个实际控制消费者场景、6个实际worker场景，以及到限S1/CRC已验。主buck电流必须带原MAIN_BUCK范围，才能与CP电流共同约束本轮2A调节；组合值无效时沿原退场。原生、封包和本机入口全部完成固定SHA后才排手机；电脑结果不代替CC/CV或90W真机验收。
