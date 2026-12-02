# 095：新连接先恢复原厂普通充电，再重入快充

094 第二轮的原装100W/原装线记录已经取回并释放手机。拔掉电脑SDP后，原broker完成主充电关闭、FCC100和HLOS ICL100的ACK；新充电器随后完成完整电池/适配器认证及认证报告。125个认证后的样本却一直是backend7/IDLE/blocked9、ICL100、主充电状态7和泵关闭；热票恢复5A后仍没有PPS或启泵写入。原片段305514字节、683条记录因人工重启缺S1/footer，仅用于定位，不能称完整CRC验收。

旧Runtime重连夹具直接把ICL改成3000并打开主充电，掩盖了真实的100mA票和enable0。保留这两个设置运行生产Runtime后，同样认证成功却没有启泵。

095让每个新连接先进入原厂普通策略，按当前源类型提交ICL、FCC、FV和enable；真实聚合回读及新电流样本完成后，才能转入原完整泵入口。当前5V PDO决定如何替换本broker已ACK的普通HLOS低票，旧源的100mA聚合值不能当作新源能力。其他客户的Min票继续由真实聚合回读限制；同一低聚合不重复提交升票，聚合实际恢复后才允许重新核入口。

本轮回电脑还实际报告FLOAT4，094没有这个普通分支。095按同机DTS和原buck模块补FLOAT/OCP的1000mA输入/1000mA电池，以及TYPEC的DCP1600/2000路径，仍受实时JEITA/连接器/八路温控限制，非PD源不依赖PD资料。没有增加私有协议或强行升压。

每次新连接先走普通策略会携带普通ICL/FV/enable票，因此最终收尾也必须完整交还。实际5V和解除主输入暂停的ACK现在从完成时间开始原两组新回读，马上由原worker采样，不把原请求尚未用完的超时当等待时间；原16秒drain、20秒PM、3秒新鲜度和两组样本保持。跨attachment的旧PPS回执在测试中按真实broker错误处理，不虚构确认成功。

247个相关ASan/UBSan场景已通过。其中新增9项保留HLOS100/enable0的SDP→PD11、原type12、PM再次恢复、低热票恢复、外部1200mA票保持及解除后重新启泵，以及FLOAT/TYPEC/OCP普通控制。完整生产公开probe、认证、GaugeBus、原Runtime、充满回充和拔插回归沿用同次重编核验。私有结构与现有字段偏移没有改动；旧mode11实验路径保留。

来源：同机原DTS `e8819394...` 的in_float/chg_float=1000/1000，原OS4 `mca_strategy_buckchg.ko` `f11238911e875cf30c8325793b11ee993b3a853595c89ce0ad25826bf65bbd41` 的断开/reset和新源输入票、主充电恢复路径，原SOCCP `d52c1b27...` 的HLOS Min聚合接口，以及已有单broker/ACK/回读生命周期。动手前已fetch UniXNU `563595abedfdfa413ad583b66b6176d82007e633` 和myron-next `f1a1bfe561226dbb48e2904e0a2e74c67d2485ed`；sheng/pandora/myron及现有Pagani参考没有可直接替换此同机控制链的实现。运行基底继续人类指定GPU015。

095还需要单次原生构建、严格封包和真机确认，不能据电脑结果称快充完成。094冻结原源码/镜像和两轮真实证据，安卓/root、17、只读27根和generation1 Data保持原规则。
