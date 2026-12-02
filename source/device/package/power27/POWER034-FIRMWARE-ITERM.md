# 034：保留固件ITERM，验证正常5V实际接管范围

031在ACK后101–1424ms读14次ITERM，均为零。032b/033之后只读取得的当前
OS4 SoCCP固件证明GET2006和GET2005跳过输出缓冲，没有硬件读取。零不能
作为终止电流的基线、读回或恢复值；继续延长确认窗不能解决这个接口缺口。
原始固件和反汇编仅保留本机，契约入口为out/stock-soccp002/firmware-property-contract.json。

034在现有mode5控制器中保留固件管理的ITERM，不读取、不设置、不恢复该属性。
JEITA的ITERM数值只作为原厂名义票据记录；provider9实际ITERM槽为null，明确
firmware_managed=true/readback_supported=false。ICL、FV与1B充电启停仍须实际
读回，FCC仍使用原有单次ACK加四个新电流样本确认，ICL/FCC最多1500mA、泵关闭。
启用充电前检查已确认的ICL/FV；停止仍读回enable0和两组新非充电样本，降低
FCC并只清理本方实际接管的ICL/FV。未知写效果继续保留所有权，不接受ACK代替
支持的读回，也不再产生没有依据的ITERM恢复0。

受影响worker验证还发现：完整PM清理后同一适配器可能继续报告type11，旧入口
只接受type10且保留上一挑战的epoch/attachment，导致恢复后不再认证或充电。
034显式恢复仅在没有pending/owned时清除上次尝试标记，接受已有支持的type10/11
重新完成主电池和适配器挑战；不复用旧认证成功，不放宽未清理所有权的拒绝。

GET202a固件实际有符号除10再减273，单位为整摄氏度。现有PACK原始值、epoch、
generation和有效性保持；仅修正T1和provider9单位说明，不新增温控投票或转换。
033两路ADC、QTM GPIO恢复及启动日志沿用，不重复ADC上机。候选参数为
mode5/auth1/PACK1/ADC0，GPU015、USB829、固定复位0及原Data保护不变。

电脑只补受影响的固件管理/正常配置/停止恢复、真实worker活跃PM和支持的FV
读回失败路径，以及新的JSON/CRC字段；未改MCA、认证、PD、JEITA或泵源码的
证据和对象复用，旧套件不重跑。电脑通过后只准备一次正常5V/完整清理及符合
条件时的活跃PM真机增量，净充入按日志首个连续180秒积分。025原装100W两轮
认证/9V/恢复5V、027被动PM、032b主连接器和033QTM结果均不重测。

保留固件ITERM是当前正常5V的接管边界，不是ITERM可控性或FFC通过。
持续连接器/PMIC热策略、PPS/MiPPS、直充泵、FFC及条件90W仍属于后续责任。
目标编译、严格预链接、签名/封包和真机结果分别记录，未取得实机证据不升
正常5V功能基线或合入主包。
