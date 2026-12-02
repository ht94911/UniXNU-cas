# 来源、复用和阅读范围

本轮固定源，不自动跟随活动 HEAD。公开仓库和旧同机代码可提供依据，不能替代当前固件、27 ABI 或实机验收。
所有研究原件位于 `/home/hua/nezha-work/ios27/power27-codex/`；聊天和手机原始资料只留本地。

| 来源/固定版本 | 已有功能和实测边界 | 本轮使用 |
| --- | --- | --- |
| [UniXNU](https://github.com/UniXNU/UniXNU/tree/b56f17c00aa0753ad9cf0714dfcac55c24e799c0) | Format2、组件/归档、DTS/ADT、arm64e、严格构建边界的官方架构 | 作为集成规范；未运行构建。官网 power 页面403时使用同一官方仓库文档源码 |
| [sheng](https://github.com/UniXNU/UniXNU-sheng/tree/679908d22cee24d15adfb1fceed9a8bf4e0d36ea) | AdspProbe、Battmgr、原生电源源服务；PR21/22约2A电池/USB5V约1.1A、PPS8.7V的有限范围 | 复用分层、native IOPMPowerSource、late registration模式；不用SM8550资源/双gauge/classic属性和17对象 |
| [pandora/data-a-live](https://github.com/ShueiTsuki/data-a-live/tree/d2c7089b0a2e6da2b1e7e843337b503ec032b2c5) | 同SM8850共享GPI gauge与SOCCP/MCA；其iOS16成果不是27二进制资格 | 迁移GPI/SOCCP板级逻辑和Qcom协议核心，补本地边界修正；不用pandora97%缩放 |
| nezha17 `device-root034/package/cpu/NezhaBattery*` | 同机旧系统有真实电量读数 | 标准命令及直接读路径参考；修掉SOC100推外接电源、无锁、永不过期等问题 |
| [myron-device](https://github.com/Typeun/myron-device/tree/d9b6be4d75f5a8169aee65b02bb23cd88968c1eb) | README明确battery与系统suspend/resume未实现；PlatformPower是guarded PMGR资格实验 | 通读相关PMGR代码/构建调用并查配置；不将其当完整电源方案 |
| [myron-next分支](https://github.com/zg7681/UniXNU-myron/tree/f1a1bfe561226dbb48e2904e0a2e74c67d2485ed) | 同SoC参考，非独立同名仓库 | 固定分支引用及上游设备记录；本轮未从其引入电池控制代码 |
| [SM8850 MCA](https://github.com/lolipuru/android_kernel_xiaomi_sm8850/tree/b5a4d4a6e628c2ade574154e7b983b1c21299648/drivers/power/supply/mca) | 有quickchg/JEITA/认证/热保护、bq27z561、SC8585变种、共享GPI定义；部分为社区逆向重建，含模板/未实现项 | 研究协议、单位与控制顺序；必须与原厂模块互证，未整体搬GPL驱动到XNU |
| [SM8735 MCA](https://github.com/xiaomi-onyx-dev/android_kernel_xiaomi_sm8735/tree/09a5a2714470988d6a84f4b3677754af1479b037) | 同协议族、非本机参数 | 交叉核定；去重相同实现，不把fork数量当独立验证 |
| [公开nezha原厂dump](https://github.com/Jiovanni-dump/xiaomi_nezha_dump/tree/bfed9bed1d7e516f6ce273c8c766feaf532289c3) | OS3.0.7.0.WPACNXM，48个电源模块2,588,248B | 静态反汇编验证消息/单位/超时；没有执行模块；不是当前OS4模块资格 |
| [Linux主线](https://github.com/torvalds/linux/tree/d48723711bae9b8cdc56719c448ba42fef28cbee) | gauge、GPI、GLINK及电源框架 | 标准单位、资源/协议对照；不能把标准qcom_battmgr替代MCA |
| [nezha v5板级补丁](https://lore.kernel.org/all/20261020-nezha-v5-2-04898d6b5f80@mentallysanemainliners.org/) | 包含bq27z561、SOCCP和USB支持；中国版BM6N6800mAh | 更接近本机的板级参考；没有90W验证 |
| [电流符号补丁讨论](https://lore.kernel.org/all/20261016124806.1789-1-26rote@gmail.com/) | Lenovo Kaanapali固件观测，作者单机验证 | 说明firmware电流与直读BQ符号不能混用 |
| [piano PR27](https://github.com/blu-sharky/linux-piano/pull/27) | 合并7a33c60fd6eda8a9c20dfda636d4e0a4efa4cbb8，head547e159934acebfbd49007c9a1a5fa790bf426b6；作者记录约45W输入峰值/36W稳态 | 全文读MCA与SC8541驱动；复用控制顺序研究，不用SC8541寄存器、2:1/双gauge和不同PDO结构 |
| [xiaomi-mipps-auth](https://github.com/ianchb/xiaomi-mipps-auth/tree/9176efbdf276b874fc0a97912a914449a88155fb) / [piano派生](https://github.com/blu-sharky/piano-mipps-auth/tree/ccdc3ce7f5200ef736d7d552eb7b387ea3bb6fd9) | Python用户态认证relay，piano加入角色切换、不同认证顺序和重连条件 | 读完整派生脚本并比对原版差异；未运行、未复制其密钥表或强制/身份猜测路径；nezha原厂batterysecret仍需核对 |

## 许可证

- 本轮独立编写的decoder/runtime/service/board/充电事务框架使用 BSD-2-Clause-Patent；实际文件带SPDX。
- 迁移的 `NezhaPowerGpi`、`NezhaGaugeBus`、`NezhaSoccp` 保留 APSL-2.0 及pandora来源标记。许可证全文在 `licenses/`。
- `vendor/qcom` 来自pandora所带UniXNU核心，保留 BSD-2-Clause-Patent 及上游版权文本。
  `dependencies.json` 同时记录**原始SHA与本地SHA**。QcomSmem/QcomGlink有本轮修改，不能称逐字节未改。
- MCA/Linux/piano/认证脚本是GPL研究参考，未把其大段实现或二进制重新标为BSD复制到本轮驱动。
  SC8585是独立写的寄存器数值解码；许可证说明不等于全部硬件行为已核实。
- 私有Apple输入、原厂模块原件、QQ原文和附件不进入源码增量。未来若引入GPL策略代码，必须单独明确许可与组件边界。

## 阅读和检索记录

已读任务提示词、项目AGENTS与最新窗口记录，以及STATUS、RUNS、IOS27、HARDWARE、BUILD、DEVICE、DUALBOOT、REUSE、PLAN。
长历史按日期识别，不把旧RAM-only/Data空白/旧payload身份套到当前包。
准备期间AGENTS已更新至117：GPU013结束后释放手机。释放记录**不构成本任务选包、构建或上机授权**。

官方构建相关46篇文档阅读聚合在 `evidence/upstream-build-reading.txt`，覆盖requirements/building、Format2迁移、profiles/feeds/lock、
components/init/archive、DTS/ADT、arm64e/PAC、ABI、XNU补丁、prelink、签名/信任、payload/bootimg、输出、日志与bring-up。
电源指南另全文阅读。实际调用链读了sheng的AdspProbe、ShengBattmgr、BatteryProbe/ShengBattery、ShengPlatformPower、CpuFreqProbe、
LegacyDisplay late caller，以及 `build-gop-legacy-display-27.py`、board/feeds和OS/arm64e profiles。
上游部分profile仍用allow-missing；本项目严格闭包要求覆盖该默认值，不能照抄。

GitHub检索覆盖HackiOS/UniXNU/设备代号、SM8850/Kaanapali、芯片型号与battery/BMS/charger/PPS/90W/thermal，
并查仓库/分支/历史、Issues/PR及官方设备列表；搜索清单见本地 `evidence/*search*.json`、`public-*`。
Linux主线、linux-next SOCCP支持、Android/common及lore正文均查阅；linux-next/common只作抓取时的上下文，未固定成可复用依赖。
不能据这些搜索宣称已穷尽互联网，当前没有找到可直接资格化的“nezha iOS27原厂90W完整方案”。

QQ按其规则本地只读检索text与当前OCR/caption，追相关上下文、引用和图片。WSL SQLite读活动WAL失败后，
改用Windows Python的只读事务；未用immutable快照忽略WAL作结论。
复核纠正了raw JSON/hash随机子串误命中：正文/OCR精确“90w”命中0。
一张115W图是其它小米手机的安卓应用估算、且自行双电芯乘二；不是nezha/iOS或独立功率计证据。
群内9V2A、mock电量、温度测点不一致等记录仅作为线索；未向QQ发送消息或上传聊天。
本地定位在 `qq-content-rescan.json`、`qq-contexts*.json`、`qq-media-supplement.json`，不把成员信息/原文复制到此文档。


036 TSENS：N0固定FDT布局与55通道热区绑定保存在本机out/tsens-next；状态地址、bit21、signed12/0.1°C复用同SM8850 pandora_cpu.c/d2c7089b。设备映射沿本项目ml_io_map，采样/暂停/恢复/日志和CPU复制沿原NezhaPowerRuntime及provider9。未复制sheng的SM8550地址、CPU调度或热投票。见POWER036-TSENS-READONLY.md。

037持续连接器：转换寄存器/500ms EOC和15ms清理来自已证N0 OS4 gen4契约及032b/033实现；GPIO2高阻/原位恢复与NTC原语沿033。原worker、发布锁、provider9和Data CRC沿现有电源实现，仅将EOC等待拆成提交与轮询。开工前fetch官方main至4f3ff5c及myron-next/f1a1bfe，阅读pandora、Pagani、fairlady、cas和umi现有电池/PM接口；没有可直接代替N0 gen4双连接器路径的组件，未更新035/036或构建feed固定版本。OS4抗烫模块仅作本地互证，未复制GPL策略主体或MOS动作。见POWER037-CONTINUOUS-CONNECTORS.md。

038收尾：依据本机035实际USB的Data卸载/ENOENT/随后drain及正常ACK顺序，在现有XNU两阶段shutdown路径加入电源archive的卸载前等待，复用本worker/stop/阶段预算并修日志错误传播。没有借用其它SoC时间或额外shutdown线程；开工前再次fetch官方main/myron-next，既有35/37与feed固定版本保持。见POWER038-BEFORE-UNMOUNT.md和本地shutdown-next定位。

099真实息屏/动态SIC触发：原request12/platform admission/PM/apply315链按固定24A446原指令验证，物理off/on只沿现有nezha DCS亮度工作线程；原PAC/379slot、实例extent保持。19实际生产方法ASanUBSan与38原指令场景通过，完整目标及180秒原装实机待；098启泵提速/097退出/16MiB保留。见POWER099-SCREEN-REQUEST.md及固定docs/IOS27-POWER-STATUS.md。

101：099实机原requested0/powered1阻断呈现后，按原24A446真实consumer365和PM155生产字段修正；state315只排DSI、原PM写requested/用户写powered、自有confirmed只在实际DCS完成更新。原32指令/22生产桥/旧099负对照证据本地；原SIC/充电core/Runtime和固定GPU015保持。见POWER101-ORIGINAL-POWER-INPUTS.md。

100冷源启泵交接：按098实际enable1回读后10.687秒额外FCC_CHECK窗口，保留本方低FCC500 ACK并让相同新源的主enable读回后回SYNC；所有升FCC仍四新样本，原认证/热票/普通回退/PPS双电压/双主输入/16秒退出不变。FV已等原profile时不要求本方改写才可准入。源为原NezhaPowerControl/BuckPolicy及097/098原厂执行链；新源100mA/enable0/FV4400及4470在同50msMCA/12msCP/8msBQ下分别18.770→11.210s、23.330→15.050s，属电脑场景。最新42实际Runtime和58相关控制ASanUBSan通过；之前41报告早于最新变更，失败15场景原因是夹具只允许指定case，已改为真实ACK/epoch/attachment/FV/enable条件并保原失败。独立未目标/上机，不将此提交的099旧显示桥重新部署；后继须以101原字段修正为基。开工fetch参考UniXNU8542980与myron-nextf1a1bfe、现有pandora/Pagani/fairlady/cas/umi无直接替代本机同MCA的完整桥。

104 SIC修正：固定N0 OS4 mi_thermald完整callback b0f2c，含原generic缓存温度、阶段滞回、动态min/max、ks/ki指针加载及sysfs票read/atoi/lseek。原config+18 ks2300000进X5作用温度变化，+20 ki188000进X6作用持续误差；旧算术片段夹具赋反。生产式改ki*e0+ks*(e0-e1)，原温度门槛与热保护保持。原mca_charger_thermal.ko及公开同板sysfs store/show证实回读为整数mA乘1000，本方下一积分沿此单位。NORMAL-SIC-BAT polling1000，原103八路采样完成后再等1000导致约1766ms；现沿同ADC所有者将转换耗时计入原周期，不重叠/重放未完转换。完整原callback72单步/714连续升温-降温场景与真实异步worker三场景ASanUBSan通过，源/原文件仅本地；目标与新实机待。开工fetch UniXNU/main8542980与myron-nextf1a1bfe，pandora/Pagani/fairlady/cas/umi无可替代此原厂SIC链实现。103桌面/真实DCSoff/type1通知及认证/PPS/4:1/主输入/FFC/CV/生命周期保留，50W短峰未达完整原厂目标。

102接101的正确PM/用户输入与DCS完成桥，合100冷源低FCC交接a403b41。Logo-only101原console同cc141c49显示856/856jobs完成、软件NGP等待无新offer；141s主线程等ISDefaults/IGestalt，但201s后为原GSEventRunModal/UIApplicationMain事件循环，不能定它为最终死锁。原slot312/completeBody指令证current6720/head6728、done7164/shown7168、frames252/waiting7204；旧退休探针用iPad5472/5480/5820/5824，已改正确只读字段，在现有30秒state_words补队列/原既有计数与无新ring。772边界输入/ASanUBSan对象未写且旧偏移负对照过；100当前42Runtime+58相关控制过。102未目标/未上机，未称Logo或息屏快充通过。

103：原24A446 admission下gated-wait342显示可用条件与type1/slot218完成通知按本机原指令验证；只在nezha现有DCS实际完成后生效，PM/user输入保持。修102停Logo具体契约缺口，Mac及实机待；见POWER103-DISPLAY-COMPLETION.md。

105原厂SIC设备/启动接续：实际OS4 mca_protocol_pd_class分类和mca_charger_thermal的init/getter联合38场景；新Pd11/认证12建立原33/67/90功率档对应6.6/12.4/15.6A初票，最终读回min(initialFCC,acceptedSIC)，非原始算术结果。USBdisconnect只清电流票，原thermald USBmonitor不清传感器历史/滞回；本方保历史、撤有效性/票，新epoch/attachment完整八路后才恢复。原低500ACK与ICL/FV/enable完成后预备已有startupcurve；命令新鲜度不足或主输入样本早于enable回读时沿原metadata刷新等待，原负585mA新源两例15.050→8.990s。原门槛/全认证/泵/保护/双电压双主输入/16s退出不变。47实际worker/58相关控制/40相关ADC-PM-diag/8低FCC边界与当前热源场景ASanUBSan过，原厂PD/thermal38联合真实指令过；Native和实机待。现有T3每完成poll保存prev、calc、accepted/initial/effective票，仍单ADC/原logger16MiB；已释放104不复测。来源原OS4与原NezhaControl/Runtime/CCCV，upstream8542980/myron-nextf1a1bfe参考保持。

106 running PPS未发旧计划撤销：沿实际105 id132/935193ms与既有Runtime/Control唯一broker；本机真实4189→4119mA/986mA/15760mV重放、原厂单monitor公式，保原PPS/热保护/ACK双新电压，未改原CP/GPI。source-onlyMac/CMS仍原授权，完整Native/实机待。见POWER106-UNSENT-PPS.md。
