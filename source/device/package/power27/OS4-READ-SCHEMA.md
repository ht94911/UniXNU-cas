# 当前 OS4 的只读 MCA 契约

2026-11-07，在人类交给电源任务的窗口中只读取得 OS4.0.0.10.XPACNXM 原厂模块、FDT 和状态。
模块保留在本地 power004/stock-readonly，不进入源码或 CI。以下摘要对应实际手机文件：

| 文件 | SHA-256 |
| --- | --- |
| mca_adsp_glink.ko | 162bd51515916bc2fc59f0a33155b9def06f40d046d4b2f72cf36134ae0614b6 |
| mca_qcom_subpmic_proxy.ko | 600b8224371997269e7446b06363b64dcea719d7a1114edf213833e403cdcf4b |
| mca_strategy_buckchg.ko | f11238911e875cf30c8325793b11ee993b3a853595c89ce0ad25826bf65bbd41 |
| mca_business_charger_comp.ko | dc725dc2a089c0e540be08a229055441381352eb28871e16cf91dac5be9b023c |

`mca_adsp_glink_read_prop` 真实指令确认 owner32778、type1、opcode1，request276B，property偏移12/sequence偏移16。
callback 验 response280B、retcode偏移16、sequence偏移20；READ1 从偏移24复制数据。
它的等待值250是 jiffies。当前完整 uname 与N0的6.12.69相同，N0配置明确HZ250，故本方读取deadline为1000ms。
通知schema暂不启用；稳定期按现有2秒刷新，不以通知任意非零值推断状态。

实际 subpmic getter/调用者与重定位确认：

- `qcom_subpmic_update_usb_type_work+0x50..0x64` 对 0x20001 发4B READ，再更新 online 缓存。
- `qcom_subpmic_get_bus_volt` 读0x20002，`get_bus_curr`读0x20004，均4B。
  当前 `usb_psy_get_prop` 直接发布返回值；日志层单独除1000，与真实安卓uevent的µV/µA口径一致。
- `get_chg_status` 读0x2001；`is_charge_done` 对同一属性比较raw5。
- 当前 `strategy_buckchg_monitor_workfunc+0x8dc..0x900` 拒绝raw>8，并查`.rodata+0x260`的9个u32：
  `[1,1,1,1,1,2,0,0,1]`。同一方法的FG完成覆盖写2。
  因此保留真实raw映射：0..4、8为原厂PMIC充电状态，5为完成，6/7为未充电；其他值未知。
  不使用公共重建源码的上层0..3枚举数值替代原厂raw编号。

该资格只支持**有线输入与PMIC状态读取**。IsCharging依据原厂状态，并不等于电池净充入为正。
普通充电是否实际持续、电量计读数是否准确、SOCCP回复和通知/无线/OTG语义，仍须本机验证。
两个独立GET不构成同步功率测量；原厂89/90W配置也不构成实测功率。

power005据此设置只读schema、四项GET和状态有效位，增加成功回应的epoch/sequence/property/raw日志。
传输仍拒绝MCA WRITE；无认证、SC8585/HL7606控制、主动ICC或90W控制后端。
在以后安卓升级/原厂固件更换后须重核模块身份与契约，不能将此profile当通用版本。

另外，power004实机证实GPU015触摸延迟25秒，而旧电源等待只有10秒，导致尚未开始DMA准备就退出。
power005保留touch-stage门槛、独占与SMMU验证，只将有界等待改为60秒并记录阶段，不强行跳过资源检查。
超时采样仍保持全部解码有效位为0，但保留原始字值供诊断。
