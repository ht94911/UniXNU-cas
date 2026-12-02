# 硬件、测量和资源所有权

2026-11-07；准备阶段仅复用电脑上的只读采集资料。未操作手机。
主要依据为 N0 `live.dtb`、2026-11-05 的原厂 FDT，以及公开 OS3 模块。
`live-props.txt` 会截断长属性，不能作为完整 JEITA/温控表输入。

```mermaid
flowchart LR
  A[原厂适配器与线缆] --> B[Type-C / 原厂 PD 协议]
  B --> C[PMIH010x 主充电路径]
  B --> D[SC8585 充电泵]
  C --> E[电池包]
  D --> E
  E --> F[bq27z561 电量计]
  F --> G[共享 QUP1 SE5 / GPI]
  D --> G
  B <--> H[SOCCP 原厂固件 / MCA]
  C <--> H
  H <--> I[AP 主机策略与电源服务]
  G <--> I
```

图中是已确认的功能关系，不代替 PCB 原理图；HL7606 的具体开关线路和各电流测点仍需原厂状态/线路核对。

| 对象 | 已有证据 | 本轮使用与边界 |
| --- | --- | --- |
| 平台 | Xiaomi 17 Ultra / nezha / SM8850（Kaanapali/Canoe） | 板级数值以本机 FDT 为准 |
| 电池 | 本机 gauge 设计容量 6800 mAh；公开 nezha v5 DTS 将中国版定义为 BM6N、25.84 Wh、最低设计 3.2 V | 单一 gauge 接口不证明物理电芯数；不对容量、电压或电流乘二。EEA 6000 mAh 不混用 |
| gauge | bq27z561_master，I²C 0x55 | 只用标准只读命令，不 unseal、不写 MAC/校准 |
| 共享总线 | QUP1 SE5 0xa94000，GPIO52/53，GPI-only，`qcom,shared`、`qcom,split-tx-dma-tre` | GPI LOCK/UNLOCK 仲裁与远端共享；不改共享 pinmux |
| DMA | GPI 0xa00000/0x60000，EE offset0x10000，GPII mask0x1f，SID0xb6 | 指定一个 GPII 全生命周期保留；验证实际分配的 DMA 地址；不自行重配 SMMU |
| clocks/ICC | GCC 基址0x100000，投票字偏移0x52008，wrapper1 bits18–21、SE5 bit27；SE5 分支0x18508 | 指定包统一管理者提供引用计数票据和三条 ICC 路径；不能保存/回写整个 GCC 字覆盖别人 |
| I²C timing | 下游 400 kHz `{div2, high5, low11, cycle22}`；100 kHz `{7,10,11,26}` | DFS index 和父频率也必须匹配原厂；表值不是任意频率下都成立 |
| 主充电 | PMIH010x 经 SOCCP/MCA；`mca,adsp_glink` 与主机策略 enabled；classic canoe charger disabled | 不按 sheng classic Battmgr 属性发包；不能假定所有策略都由远端独立执行 |
| SOCCP | remote PID19，SMP2P in617/out616，IPCC client13 signal0/2，`PMIC_RTR_SOCCP_APPS` | attach 已由平台启动的远端；不加载/复位 SOCCP/ADSP，不清全局 IPCC 接收寄存器 |
| SMEM | 0x81d00000/0x200000，TCSR mutex3 0x1f43000 | 所有 AP 分配者共用软件锁，再取硬件锁；电源不能另造独立锁冒充共享互斥 |
| SC8585 | master0x6e，device ID寄存器0x6e预期0x85 | 不是 SC8581/SC8541；控制0x0a与0x15包含事件位，读取也要求事件所有权 |
| HL7606 | 同总线0x53 | 已调查存在；具体线路/使能/IRQ及驱动迁移未完成 |
| 无线充 | SC96281，QUP4 0x1a8c000，0x33 | 不使用 generic disabled CPS4061；本轮尚未实现无线控制 |

## 电量字段

| 标准命令 | 物理含义/类型 | 发布口径 | 有效性 |
| --- | --- | --- | --- |
| 0x08 | u16 电池接口 mV | Voltage | 2500–5000 mV 为本读取层合理区间；不是充电保护阈值 |
| 0x0c | i16 mA，充电正/放电负 | Amperage/InstantAmperage | `0xffff` 是 −1 mA；不当成 unsigned 无效值 |
| 0x06 | u16，0.1 K | Temperature = raw×10−27315，0.01 °C | 不把原厂整数2730近似当校准 |
| 0x2c | u16 RSOC，0–100 | CurrentCapacity/MaxCapacity = RSOC/100 | 原始计量百分比；不是已对齐安卓 UI 百分比 |
| 0x10/0x12/0x3c | u16，remaining/full/design mAh | AppleRawCurrentCapacity/AppleRawMaxCapacity/DesignCapacity | remaining0有效；full/design0无效 |
| 0x2a | u16 cycle count | CycleCount | 0有效 |
| 0x0a | flags.FC bit5 | 诊断 full_flag | 不能单独证明外接电源或充电完成 |
| 0x2e | SOH 标准字 | 保留 raw | 未用低字节伪造 Apple 电池健康/身份 |

旧 nezha17 已有直接读数例：45%、3825 mV、−497 mA、37 °C、2653/5941/6800 mAh、318 次循环。
这是同机旧系统读数依据，不是本轮 27 结果。当前服务无虚构电池序列号、制造日期、健康百分比或剩余时间估算。
每轮完成快照有 generation/单调时间；gauge TTL15 s、charger TTL5 s、整批最大偏差2 s。
这是有界顺序采样，不是 gauge 所有寄存器的硬件锁存。两个独立 USB GET 不生成实测功率。

## MCA 原厂二进制核对

公开原厂 dump 固定 `Jiovanni-dump/xiaomi_nezha_dump@bfed9bed1d7e516f6ce273c8c766feaf532289c3`，
版本 **OS3.0.7.0.WPACNXM**；不是本机当前 OS4 的完整资格证据。48个电源模块保存在研究目录，未复制进本源码提交。

| 字段 | 确认的编号/格式 | 核对点 |
| --- | --- | --- |
| 请求/响应 | owner0x800a，READ1/WRITE2，276/280B，sequence | `mca_adsp_glink` |
| 外接输入 | 0x20001，4B | `get_online` 只读缓存；`update_usb_type_work+0x50..0x74` 实际 GET 后更新该缓存，不能只读 getter 就断言不存在远端属性 |
| 主充电状态 | 0x2001，4B | `get_chg_status`；`is_charge_done+0x60` 比较 raw5 |
| USB电压/电流 | 0x20002/0x20004，µV/µA | `get_bus_volt/get_bus_curr`；不是旧注释0x0004 |
| PPS请求/状态 | 0x2101a/0x2101c | 请求为 `(mV/20)<<16 | (mA/50)`；状态同档位单位，不能当实际输入功率 |
| PDO列表 | 0x21014；每项16B | `get_pdos`；piano是0x21011/12B，禁止混用 |
| MCA超时 | 250 jiffies；N0 HZ250对应1000ms | 原厂 wait_for_completion_timeout 参数；社区源码250ms不是同一时间 |
| 通知 | 272B envelope；ID和payload分开 | 只触发重新读取；不把通知0的任意非零payload直接当online |

下游主充电状态枚举是 inhibit/trickle/precharge/fullon/taper/termination/pause/disabled/fast-linear，
其上层策略又转为0–3状态。它与 Linux POWER_SUPPLY_STATUS 不是同一枚举。
当前代码要求显式 `status_valid_mask/status_charging_mask/status_done`；未确认的状态保持未知。
PACK_VBAT/IBAT/TBAT 在 pandora 分析注释与社区 MCA 源间存在0x2027/28/2b和0x2026/27/2a差异，未自动绑定。

## 所有权和寿命

1. 初始化 caller 先核独占 AP GPII 和 AP↔SOCCP edge/共享 PMIC channel。若指定包已有 UCSI/音频使用该 edge，应把电源挂到其 dispatcher；不能启动第二份 SOCCP。
2. 资源票据在 DMA 停止确认前不可撤销，采样间关闭 clock vote 也不能让出 GPII。只释放自己的 GCC/ICC 票据。
3. DMA 缓冲永久保留；命令/解锁/停止未确认即 quarantine，既不复用内存，也不发全局 reset。
4. SOCCP 重建只凭有效远端 restart 或 down→ready；坏 FIFO/坏头本身不是清空流量的许可。映射变更且无法取得重启证据时保留失败，交平台 owner 恢复。
5. 原生 PM 回调通过线程暂停/恢复/停止接口接续；未确认 quiesce 不确认转换。此处不能保证系统在故障时成功睡眠/关机，必须在指定包核 PM 超时处理。
