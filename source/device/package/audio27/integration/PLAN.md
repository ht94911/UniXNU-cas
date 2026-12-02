# 指定测试包后的音频接入清单

GPU015已由人类指定，独立副本已完成来源锁定和原生归档/SCM接入，004/005真实原生构建均已成功。004已完成真机只读资源采集、正常USB回安卓和最简后验并释放手机；006电脑资源绑定继续。
`draft.json` 的 `enabled=false` 指完整DSP/端点仍关闭，`na=1`仅为只读资源诊断。
本清单描述完整接入顺序；电脑集成授权不等于新的手机窗口。

## 1. 固定人类指定的包

记录该包完整源码提交、各依赖提交、kernel/payload/boot SHA、真实 donor、编译记录、
已验 GPU/触摸/背光/USB、菜单和原 Data/seed 身份。在独立副本应用音频提交，保留原包。
以实际 24A446/iPhone 包为准，不因为参考源码来自 078 就替人类选 078。

复用该包现有 Format 2、package.sh/归档/签名/日志流程，不移植另一套构建或 USB 系统。
原17、主包指针、只读27根、安卓/root、分区及已存在持久Data保持原授权边界。
音频通过 addon 交付，保留原 seed 和全部原有插件，不重置 Data 或提高 generation。

## 2. 形成共有资源合同

由指定包的 SoC/平台拥有者提供 `NaAssemblyPlan` 的真实输入。源码中的回调是必须绑定
的依赖契约，不是“返回成功”的占位实现，也不会自动发现空闲槽并占用。

| 输入/回调 | 必须核实的合同 |
| --- | --- |
| `adsp_lease`、固件映射 | PAS1/36、两个 carveout 与启动链明确归该音频生命周期所有 |
| `ops.smem_lock/unlock` | 复用现有 SMEM HW lock，范围限定 apps→ADSP 分区；临界区不等待远端 |
| `ops.doorbell`、IPCC 分发 | 复用唯一 IPCC 拥有者；仅发送 LPASS signal0/2，分发 LPASS signal2 给 `na_assembly_smp2p`；不得第二次读取清除全局 RX FIFO |
| `proxy` | 使用共有 QMP mailbox/RSC TCS 租约，明确分配的 TCS，RMW/完成状态无伪成功，不抢 Wi-Fi 投票 |
| `pas` | 应用并重新审核 `nezha-scm-audio-pas.patch`，复用既有全局 SCM/WAITQ 锁；本GPU015副本已合入；真实Mac编译和运行仍须核验 |
| `smmu` | 指定空闲并已保留的 bank、ASID、4个SMR slots、输出位宽、功率与 fault handler；配置观察期间持有共有配置合同；不全局reset、不bypass |
| `board` | GPIO/GENI/GCC/TX/VA/SWR 精确窗口和位掩码归音频，read/update 由共有拥有者串行化；其他消费者投票不被覆盖 |
| `board.mic_rails` | L15B_E0 1.8V、B1B_E0 3.4V 的真实共有VRM投票/回执；不操作USBSS或耳机线路 |
| `ops.sync/host_time` | 使用所选XNU的缓存、屏障与系统时钟；目标物理连续缓冲独立于用户映射 |

当前源代码包含针对上述板级窗口的实际配置顺序、GENI/SoundWire读写、协议与回收逻辑；
将回调接到“哪一份现有共有拥有者”的具体符号，必须在指定包后确定。若该包没有资源仲裁，
先补共有SoC接口并审计，不能用一个常量 `lease=1` 代替，也不能让各子系统分别操作同一控制器。

## 3. 私有输入与初始化

使用已经取回且逐文件校验的原厂资料；无需再为“资料缺失”重复下载。
原件、ACDB图、校准、IPSW与QQ记录全部留在Git/外部服务之外。

1. 固定两个 MDT 与各分段、TAS v7 tuning、出厂电阻/温度、ACDB和选路的SHA。
   核实 TAS revision0x78 的实际读值；未知时不能填写任意mask/型号放行功放。
2. `tools/inspect_acdb.py` 可只读检查候选。人类指定包后，才使用 `prepare_graph.py`
   为选中的 output/capture/VI 写私有 PSPKGR01 输入；使用既有 pandora 容器。
   不依据“图存在”断言它是 Android 当前活动图。核所有 tag/IID、TDM媒体格式、TI ABI 与 VI。
3. 使用 `na_native_allocate`/所选包已有分配器准备输出/可选输入/VI、两个 metadata 和 SMMU 表池，
   取得独立低 IOVA。把所有非本驱动保留区域加入冲突表；表池、metadata、PCM互不重叠。
   Firmware、MMIO通过 `na_native_map` 或已有等价接口映射，物理资源须与租约一致。
4. `nezha_audio_allocate_maps` 创建独立只读状态/输入及可写输出页。它们不直接供DSP访问。
5. 填满 `NaAssemblyPlan` 后调用 `na_assembly_init`。这一步验证输入、准备CPU缓冲和只读资源信息，
   不启动PAS、不写firmware carveout、不编程SMMU、不打开功放。任何失败均保留准确状态。
6. 由原板级 late initializer 在依赖就绪后调用 `nezha_audio_worker_start(&assembly.driver)`。
   初始化仅一次；worker确认代理投票→PAS1和36停止→安装SMMU→SMP2P发布→DTB和主固件→
   实际SMP2P事件/ready→GLINK初始化/重设自有FIFO索引→真实handover及临时投票释放→
   GPR/APM/PRM→静音端点识别→发布服务。
7. 不通过硬件探针就不发布服务。HAL请求后才开图/排队PCM；VI运行及真实配置回执在功放激活之前。

`NaAssembly`、计划引用的图/tuning/固件字节、映射与租约具有整个worker生命周期。
失败、失联或不能确认停止时保留DSP可见内存；禁止在另一个线程清零对象后重试。

## 4. 原生对象、HAL 与 addon

- 原生 `.c/.cpp` 用指定27包的 C/C++ 编译记录与生成头文件。`IOKIT_ENABLE_SHARED_PTR`
  与当前原生 raw OSPtr 假设不符时停止重新审计。检查整数辅助符号、KPI、PAC和目标部署版本；
  文档里的arm64/iOS17示例不是本包ABI。
- `NezhaAudioService.cpp` 的构造器按 sheng 已有机制从 `__mod_init_func` 中分离，保留
  `__GLOBAL__sub_I_NezhaAudioService.cpp`，由 native worker 的 preModLoad/postModLoad 调用一次。
  不同时注册两份同名类。`NezhaAudio27`/`NezhaAudio27UserClient`是本服务名。
- HAL沿现有 `build-sheng-audio-hal.py` 方式，使用macOS SDK的AudioServerPlugIn声明和所选
  iPhoneOS SDK，目标arm64e/iOS27。编译 `hal/NezhaAudioPlugIn.c`、`hal/AudioClock.c`、
  `core/AudioRing.c`，复制本目录 `hal/Info.plist`。不能只编译插件主文件遗漏两个依赖。
- 核实际 `AudioServerPlugInDriverInterface` 函数签名、UInt64时间戳参数、CF/IOKit导入、
  发现run loop的调度、实际音频server进程和沙箱准入。004/005已完成SDK类型、完整内核链接和HAL导入核验；手机运行仍待验证。
- 沿现有 audio addon 挂载，将 bundle 放在 `/private/var/ngpu/audio/NezhaAudio27.driver`。
  原挂载补丁的检查路径硬编码 `ShengAudio.driver/Info.plist`，副本中应匹配新的bundle名；
  保留 `BuiltinAudioPlugin.driver` 的union可见性，不能只换文件名却保留旧成功检查。
- 代码签名、4KiB页和新CDHash用该包现有owner trust流程，保留原Apple与GPU条目。
  addon与trust形成一对固定输入；不修改只读OS/SystemOS，不新建或覆盖手机Data文件。
- CoreAudio修正只接受原donor固定UUID/代码/常量，已是19.2MHz直接返回；所选包使用另一
  修正或另一个donor时先重新资格审查。不能放宽到任意用户地址改写。

## 5. 检查与真机次序

九组实际C测试已用GCC13/ASan/UBSan和GPU015实际ArmSmmu4K1811b6通过。
然后构建原生对象与HAL，核symbols/classes/cctors/依赖闭包/严格预链接和签名。
复用现有本地流程；需要macOS时在已有授权范围按排队加执行时间选择，私有输入不上传。

接入原USB provider，不另建COM拥有者。固定状态可从 `nezha_audio27_stats` 接到有界快照；
录音诊断调用 `na_runtime_probe_capture` 时必须通过原会话身份/序号检查且持有音频owner gate。
`capture_probe_allowed`默认0；显式请求最大96000帧，统计不含录音文件，不自动升级输入能力。
正常HAL输入需已知音源直接PCM验证后，在下一份明确候选中设 `capture_proven`。

验收顺序：

1. 固件ready/handover、GLINK/GPR/APM/PRM；记录失败层，不能仅数发送次数。
2. TAS准确ID、静音/上电/故障和关断、VI反馈及每机校准回执；从低音量的已知PCM开始。
3. WCD枚举、micbias/ADC/DEC/codec-DMA；授权已知音源下观察真实返回长度/周期/幅值统计。
4. 系统应用经HAL播放、录音；重复启停、客户端退出重开、音量与静音、声道、长时间运行。
5. 固定包已支持的GPU/Wi-Fi并发及睡眠状态；音频的系统休眠/恢复和硬故障自动恢复不能预先标通过。

实际测试需要适用手机窗口。按人类最新最简检查要求复用已有资格与保护记录，仅做必要前后验，
不抢他人的窗口/采集器。固定定时复位仍为0，重启权按指定包最新直接授权判断。

保留诊断版本、提升音频基线、合入主包分别决定。音频关闭时不调用assembly/worker、不挂载
新HAL，回退使用原包；原主包指针由人类及主聊天决定，本会话不主动发消息。

## GPU015资源检查候选

`na=1`通过既有BSD晚期入口启动单线程。等待实际`nezha_touch_stage=7`最长120秒，
随后固定读取apps SMMU的ID/SMR/S2CR、非stage2上下文的SCTLR/ACTLR/CBAR/CBA2R/ASID，
RSC4.3的三个ACTIVE TCS及GCC共享投票字。读前不会开启任何新的时钟/rail，不访问
LPASS、功放、SMEM锁或IPCC FIFO，不修改touch/UFS代码、GPU参数、Data或原seed。

复用USB provider注册：ID8/version1/name`nezhaaudio`，仅`SNAPSHOT`和`HISTORY`。
SNAPSHOT给完整状态与错误位置。HISTORY arg0=0返回SMR/S2CR，arg0=1返回bank信息，
cursor是固定表索引，每页最多8行；arg1/experiment必须0。所有查询只读已发布的软件
快照，不从USB线程访问MMIO；读失败不把未填行作为硬件结果。ID冲突拒绝注册。

完整DSP接入仍需显式平台租约；即使快照显示某bank/slot空闲也不能直接据此占用。
下一步骤须将已保存的实际快照、所选源码的所有消费者和停机证据组成分配表，并接入共有
配置锁、TCS与GCC位级保护、IPCC分发/SMEM锁和麦克风rail回执。

原生001失败已加密取回并核run/head/attempt/完整ZIP SHA/CMS。HAL真实编译/签名通过。
原生002修正共享头到框架的`kits/ArmSmmu4K`，固定1811b6及完整文件SHA；
不再按`package/gpu/adreno`留存副本编译。明确关闭`ttbr0_switched`。
C++的内存选项改用IOOptionBits，完整导入IOPlatformExpert类型。CoreAudio修正通过
单独C翻译单元读取所选XNU真实task字段，仅该文件启用MACH_KERNEL_PRIVATE，
不复制私有结构或填固定偏移。

原生002未到音频编译：QcomXnuUsbDebug消费者SHA拒绝新增的bsd_init调用。原生003
恢复GPU015原bsd_init补丁，启动调用移入已有`nezha_adreno840_start`的板级分发，
其余GPU实现逐字节不变。音频仍自行检查na=1、仅一次等待触摸并读取。
物理DMA分配/查询显式kIOMemoryMapperNone，避免系统mapper地址被误作PAS/页表物理地址。
