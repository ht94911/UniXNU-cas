# power023：原厂认证和固定9V实测

本轮沿已经启动的023继续，没有重复写payload或boot。源码为
`5b27e9ce75eb9aaa6e6da46970a433efbc0e7fb9`，Native42671810951/attempt2；
boot SHA-256为`0c0fe1e6c0c18fe5c33999e86b219aa7ff0bcaa3e3b259c9348f354cd2a2d013`，
payload为`4e22de6ffbf2d77d7e1cb17c90cd11a99ad1695b3f2256d6c4cb2eacebb415c7`。
原始记录在本机既有`n27-power023-gpu015/run-charger-local-001`，共享入口为
`runs/2026-11-10-power27-gpu015-023-charger-local001`。

主电池认证实际通过；身份查询为BM6N、有效位3、厂家代码F、错误0。人类使用
MDY-18-EW原厂100W USB-A充电器和原厂线。适配器SVID2717/IDdd62、DFP请求及
完整HMAC认证通过，1318530ms记录DONE/verified1/error0。DONE持有本方已发布
报告的bit2是正常状态，不要求在充电期间先释放该报告。

七次控制按实际回执排列：FCC500、OVP低位15→0、9V、FCC1500、FCC500、5V、
OVP低位0→15。控制完成返回1，元数据完成返回0，两个接口分别解释。实际
VBUS最高8.964V，有124个有效9V样本、120个1500mA电流响应样本和64个恢复
5V/原OVP样本；电池净电流反馈493→1491mA。全部泵样本有效且关闭。

按时间选首个连续180秒，1314000–1494000ms，79个内部样本，最大间隔2353ms。
电池净电流积分68.789826mAh、平均1375.7965mA；BQ剩余容量计变化61.835845mAh。
这两个测量口径分别报告。SOC83–84%，电池32.95–33.35°C。BUCK支路电流不能
当总USB输入电流，本轮没有总输入功率或90W验收。

实际拔线后，WRITE21013=0有成功ACK，但READ2100b仍为1。023把后者当成本方
报告清零读回，最终auth_state22/owned2/error9。当前OS4原厂模块
`qcom_adsp_pd_protocol.ko`（SHA-256
`a2fde5d33ee5c696a69132e511e17ca9d3285306790d278433fe8062f5f1b68e`）
的setter在0xbd8写21013，然后在0xbec读2100b到结构+0x44作为诊断；0xc44的
getter返回结构+0xc本方报告缓存。两个字段不能混用，024据此修复清理。

接回电脑后新USB会话成立，核心错误0；buffer_overflow346645、contended2028
仍保存，不能称USB流完整无损。唯一正常XNU请求
`b771ecc06dc14c7385777b72425c1492`绑定session`f914768c88a59c81`/seq5d；
wire只确认queued。最终USB日志另证正常关机完成及MACH Reboot，未出现022
的关机等待panic。本机ADB等待60秒失败记录保留，命令没有重发。人类改接113
并开机后，实际Android boot_completed/root及必要保护后验通过。

自有电源日志152157B，SHA-256
`1149fbd54b8c78442e6a9462c01ab8e479c92fb7a003638a89e1a7c7565844e1`，
CRC及466条计数通过：327P1/89A1/44A2/4U1/1S1/1CPREG，drop0、未截断。
只读APFS读取5902336B，前后Data头相同。2026-11-09T19:56:15UTC已释放113，
采集器20684退出、自有回环SSH转发关闭。Data仍generation1/原seed，1018494
页已存在；135168B前缀为`f4cfcdf631a8cc073a36d414b372c4c747609557bb546be223f49b439fef7e8d`，
全Data SHA未知。安卓日用正常是人类指定默认假定，不记成当次人工验收。

相对022为进步：保留023诊断，升级原厂认证、受限固定9V/1500mA及恢复、终止
worker后正常关机完成这几个分项；认证清理尚未通过。原013普通控制和017
ADC/本方PM证据保留，不合主包。完整温度/满充回充策略、PPS/MiPPS、泵直充
及条件90W目标继续。
