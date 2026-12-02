# 028：先取得真实PACK_TBAT原始值

028承接已上机的027入口与现有MCA队列，增加可选`nezha-power-pack-tbat=1`。
原厂OS4 `qcom_subpmic_get_pack_tbat@0x21ec`在0x2200读取0x202a的4字节。
其Linux调用者直接保留整数；当前还没有足够真机样本确认温度单位。

新增读取接在原有online/status/USB电压/主BUCK电流之后，仍只有一个请求在途。
回复须匹配现有MCA epoch/sequence/property，原始有符号值随整组提交；它不替代
BQ温度，不发布Celsius温度或参与温控投票。固件拒绝、超时只撤回PACK有效位，
保留原有四项读数。挂起、link变化和超过原充电采样期限的值同样失效。

provider9仅在启用时增加thermal原始值、错误、epoch/generation/采样时间及
units_confirmed=false；两个复制之间的代次不一致返回BUSY。T1日志保存PACK原值
与同组BQ原始温度/centi-C，以及已有充电泵die温度/采样时间。既有日志CRC、
预算和未知记录拒绝继续使用，旧策略/控制/认证和14列JSON不变。

本候选准备使用mode5、auth=0、pack-tbat=1。现有mode5缺认证材料的控制门使
普通充电控制关闭；此轮目标是补温度单位与有效性证据，不能当认证或充电修复。
027原装100W正常5V候选及025已验充电分项分别保留，不重复已过PM/认证试验。

仅新增PACK宿主场景和消费者检查，未变的核心、ABI、已有试验引用原证据。
尚未实现gen4 SPMI转换/所有权或完整原厂热投票；ADC通道与168点表的电脑证据
独立保留。原安卓/root/17/只读27根、generation1 Data、主包及固定复位0不变。
