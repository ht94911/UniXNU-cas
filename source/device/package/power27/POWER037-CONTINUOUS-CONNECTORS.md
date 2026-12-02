# 037：持续连接器温度

037从036/e72e549继续，默认mode2/auth0/PACK1/ADC3/TSENS1。035的固定人工
5V候选保持；036尚未上机的55通道温度代码逐字节保留。该增量补主连接器与
QTM第二连接器的持续物理转换、有效性及本方worker的暂停恢复，不改充电票。

硬件路径沿032b/033已验证的N0 SDAM0、v8 EE0所有权、原ratiometric配置和
NTC换算。QTM仍只使用033的GPIO2/PPID189 EN_CTL bit7高阻租约，每次转换
清理后严格恢复原位值；不扩大GPIO、TSENS、时钟、IRQ或SPMI写入范围。

原单次ADC接口的500ms EOC等待不能直接放进MCA循环。新begin只提交一次
转换；原worker每次先处理MCA，再poll同一转换，不在EOC等待期间睡眠。
EOC必须在原500ms期限内观察到，之后复用原15ms有界清理。CONFIG、转换
REQUEST或清理结果不确定时保留原所有权，只允许原quiesce的观察/一次未
尝试清理，不重新提交请求。原np_gen4_adc_read函数体保留，旧单次证据沿用。

同一代依次读取两通道，分别保存实际完成时间，完成后等待1000ms再开始下一
代；不是同时采样或固定实际1秒间隔。两路分别保留raw、NTC结果、错误和
quiescence。quiet的失败形成部分代，失败温度没有默认25°C或0°C；资源不
安静则发布retained及原错误、结束worker。暂停、退出或超过3000ms时撤有效
mask，保留原raw和IO错误；成功恢复先完成资源重验，再启动新的转换。

已有provider9 SNAPSHOT和2048B上限保持。新HISTORY选择为arg1=2、arg0=0、
cursor=0，返回type=connectors、generation、begin_ms/end_ms、attempted、
valid_mask、retained、units=centiC及两行：

`[channel, sampled_ms, raw, c1024_or_null, centiC_or_null, io_error, converted, quiescent]`

读取仅复制已发布CPU数据。Data仍用原262144B日志，新增T3同代两路记录，
原CRC/drop/footer处理保持；新parser只扩充允许的记录类型。暂停撤有效性
须结合真实lifecycle和HISTORY，不能用采样停止代替PM完成。

新增电脑资格为异步核心7种情况、实际原生适配器5种、真实worker5种、新
HISTORY回复与两组T3 CRC。NTC、单次ADC、GPIO原语、认证、9V、已完成的
被动PM及原180秒积分不重跑。下一步是本候选原生目标/ABI/严格预链接/封包
及连续温度真机；电脑结果不升级整套温控、电源或主包。

当前OS4原厂模块已经确认65/55迟滞及组合温度/温升条件，80°C为另一条带
GPIO动作的MOS保护路径。该契约与板温事件来源证据保存在本机
out/connector-next/OS4-connector-antiburn-contract.json；本候选不选择原厂
缓存温度、25°C下限或未确认的板温，也不增加MOS GPIO动作。热策略消费者
在有效持续温度的实际结果上接续。
