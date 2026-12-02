# 068：原厂APDO倍率接入现有PPS与调节执行者

基于066已实测CC调压与完整日志、067已实测停泵4:1主寄存器，新增可选`nezha-power=9`。保留GPU015、原mode6/7/8与既有单worker。当前原生、封包与真机待验。

实际APDO沿NezhaAdapterPolicy选择2:1/4:1，N0单gauge/supportmode6；同版原BUCK状态19和本机FDT support_pps_100w=3实际对两SKU均返回1，不读不存在的MCA属性。原battery4A调试预算按倍率换算：2:1请求2A、4:1请求1A；原厂适配器能力、90W额定值和实验请求分别记录，主buck继续500mA。初始目标为原2*CP_VBAT+300或4*CP_VBAT+600，20mV取整且位于实际APDO和20V上限。

由原Buck串行流程完成原FCC500反馈、停泵模式配置、5s看门狗、PPS ACK、两组新PMIC/CP电压、唯一CHG_EN和原300ms读回。模式0/1与整个主寄存器读回一致才启泵；运行看门狗沿同worker、同ownedbank。当前gauge循环次数与正常ATL温区曲线送原调压表；旧mode8始终ratio2，mode9按实际选倍率。原300秒期限、当前认证、ADC、连接器热投票、JEITA、主buck电流范围、源变更处理沿用；退出停泵、恢复ADC、100mA、测得5V和原模式后才释放。

没有新增线程、MCA通道、协议跳过或trace设施。NpChargePolicy的既有描述消费者继续单独验证；硬件运行只有原NezhaPowerControl/Buck/Runtime这一条路径。自有日志仍1MiB到限保留S1，记录倍率/PDO/请求电流/cycles有效性，JSON与USB原长度保持。

电脑验证：原APDO四选择/support19八结果、ratio2-188与ratio4-28/循环42原厂指令互证；14实际控制场景（源/能力变化、模式、CC/CV、唯一请求与双新电压）、6实际worker场景（完整CC-CV、丢回执、认证撤销、停机、日志到限）、模式0/1各13启泵读回、11运行mode0看门狗、5mode0/5mode1板级回调、原15CCCV/19worker回归、4完整bootstrap及当前诊断消费者通过ASan/UBSan。目标原生必须重编新增NezhaAdapterPolicy与全部当前私有头生产者/消费者。

来源：本机N0 FDT与同版mca_strategy_quickchg.ko/mca_strategy_buckchg.ko实际ARM64指令、066和067的原单worker/主保护/300ms启泵及正常退出。原件仅留本机out/adapter-policy-next-primary47671；不上传。最新framework0c1bac3/myron-nextf1a1bfe仅参考，运行固定GPU015框架88604d0。

完整4:1启泵与CC-CV仍需同机真实验证；FFC、高电流合票、可比低SOC下90W峰值/温度曲线未验。完成全部电脑/原生/封包/本机入口固定SHA后才排手机，按本轮物理换线回复收原装充电器日志。
