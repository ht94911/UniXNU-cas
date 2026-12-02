# 036：N0 TSENS状态读取

036从035/de908698继续，默认仅选择mode2读取、auth0、PACK1、ADC0和TSENS1。
035正常5V/ITERM/Min投票实现保留，原035固定镜像和本机人工充电队列不变。
本增量只补SoC温度来源、实际worker生命周期和已有USB/本地日志出口；不设置
TSENS时钟、阈值、IRQ、清除或初始化寄存器，不加入热投票。

GPU015的NezhaCpu.c已在CPU内部采样28个CPU/GPU/DDR通道并参与原温控。
其映射/原始读取为私有static接口，对外日志为整度now/peak；本轮保留该实现。
电源需要另外27个N0通道及55通道的raw/有效性/0.1°C独立批次，所以使用同一
status协议的只读视图。这里不重验CPU节流、GPU频率或已验性能。

地址来自已保存N0原厂FDT的七组TM：0xc229000至0xc22f000，通道数
5/12/7/4/8/12/7。状态只读TM+0xa0+4*s，SROT保留为来源记录但不访问。
读取协议复用同SM8850 pandora_cpu.c/d2c7089b：bit21有效，低12位有符号，
单位0.1°C。实际N0 thermal-zones有98项，55项TSENS恰好覆盖55个通道，
其它43项保留各自原厂provider。原始FDT和完整绑定记录只留本机out/tsens-next；
没有把原始厂商资料或热区阈值混进源码。

`ml_io_map`沿本项目和pandora已有设备映射方式，仅映射七个TM页。缺失页通过
ENXIO和逐通道read/valid flags记录，不重复映射。单个状态字无有效位时没有
温度；有效0°C与无效零状态分开。0.1°C负值保留，不整除为零。

已有电源worker每10秒读取一批55个状态字，记录独立generation及读取开始/
结束时间。这是硬件last reading，不能证明同一时刻采样或已执行新转换。
同一批通过已有snapshotLock发布。暂停/退出和30秒失效都撤掉温度有效性，
恢复后的第一批重新读取；读取错误不复用前一批温度，也不改变普通充电策略。
新TSENS日志只是观测，同次worker PM只验这个新增来源的失效/恢复。

已有provider9的SNAPSHOT与2048B上限保持。读取TSENS使用已有HISTORY操作：
`arg1=1, arg0=controller(0..6), cursor=0`；其它未知选择明确拒绝。每个回复包含
type=tsens、controller、generation、begin_ms/end_ms、error、units=deciC、
last_status_words=true、thermal_vote=false及逐传感器六列：

`[sensor, raw_status, deciC_or_null, io_error, read_ok, valid]`

该请求只复制CPU快照，不触MMIO、不触发充电或PM。原充电HISTORY仍用arg1=0。
本地Data日志沿现有262144B限额，新增T2行按controller保存raw/dc/io数组和
read/valid mask；同一generation七行齐全才可组成55通道批次。未写入的行仍由
原日志dropped/CRC记录，不补写旧批次，不新建trace或手机文件。

电脑已沿用原只读解码核心的7组ASan/UBSan。新增设备适配3场景、实际worker
3场景、provider分组/负值/null/宽整数/拒绝/截断及两组T2 CRC已通过；没有运行
原充电认证、9V、连接器ADC、被动PM或原180秒积分测试。接下来仍须原生目标/
ABI、严格预链接和固定封包；真机再验实际映射、55通道有效位、时间变化与
同次暂停/恢复。电脑用例不升级温控或整套电源基线，不合主包。
