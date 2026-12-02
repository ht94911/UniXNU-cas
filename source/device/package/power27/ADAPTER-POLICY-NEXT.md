# APDO与原厂倍率的策略消费者

从已验电脑候选066/source3f97c8d建立独立codex/power27-adapter-policy。066、067实测记录保持；现已接入可选mode9的原Buck/单worker，当前原生与真机待验，见POWER068-ADAPTER.md。

`np_adapter_select` 消费当前N0 APDO：有线单gauge、support_mode6，按原厂阈值给出2:1/4:1、原PDO索引和容量；与同版OS4真实ARM64模式选择四场景逐字段一致。type11需要原BUCK support19状态，type12沿原分支无需它；固定PDO不与APDO竞争，容量同值时保留原顺序及电流规则。原厂2:1单泵11000mA/max12000mA、4:1单泵15600mA只作为能力描述。

`np_charge_adapter_step` 将选择结果、当前电池曲线、电缆/输入/热预算与90000mW上限送给原`np_charge_step`一次请求状态机。初始目标沿原2*VBAT+300或4*VBAT+600，按20mV编码；预算按50mA向下，显式2A/4A测试预算继续限制；同source保存已请求目标直到退场。低电流转主充电、温区降档、APDO或附件变更、未知状态取消旧增量，原ACK/等待/disable/release顺序保持。USB数据预算取小；缺实际认证/保护/热事实不替代为有效，软件/能力不能当实测90W。

电脑验证覆盖实际原厂四模式选择、原有核心契约、完整新事务生命周期、限制到2A/4A、30W预算、线材/USB预算、陈旧APDO/曲线、物理附件变化、CV曲线降档取消旧使能ACK。ASan/UBSan通过。没有引入新线程、总线访问或trace，不以该结果代替真实CC/CV/模式0/90W验收。

来源：本机原N0 FDT、mca_strategy_quickchg.ko/sourceSHA7f0577b81b821d1ff537aad129b4bc127a991a12ceee0f0cb11c700169555239、实际support19与既有NezhaPd/NezhaCharge。参考原件只留本机out/adapter-policy-next-primary47671，不上传厂商材料。

调压增量：`np_cccv_delta_ratio` 复用原N0 ratio2/4电压表，原ratio2调用保持。4:1实际原模块28场景全部匹配，CC正向20/100/200/260/500/600mV、中段CV按40mV单位折半、末CV固定20mV、回压最多100mV；2:1原188场景及原温区/阶段/附件/计时用例在当前源码上保持。只增加策略算术入口，原066手机版本不变；实际worker接入与完整CC/CV和90W仍待。

循环次数增量：从同机原FDT的drop_fv_cycle300/drop_fv_value20，以及原regulation实际指令核定，4:1上调表在≤300、301–799、≥800cycles各自选档，末行近压判断恢复原20mV。当前066实测cycle331，不复用0cycle的大步进。NpCccv直接保留本代际的gauge.cycles与NP_CYCLES有效位、曲线末行；4:1缺有效循环读数时沿已有事务撤旧动作。42个原模块cycle边界场景与原ratio2-188差分、原stage/温区/附件/时序及实际adapter消费者/missing-cycle场景ASanUBSan通过。该修改仍只在离线策略树，067原生和镜像固定不变。

适配器输入电流预算：已有消费者先把曲线、电池预算和显式试验预算取小，再用所选ratio换算输入上限并按50mA向下编码，最后按实际输入请求回算电池请求。4:1/4A不会再发2A，改为1A；2:1/4A仍2A，15600mA单泵能力对应4:1输入3900mA。原线材、USB、板端功率、thermal_input_ma和输入预算仍同时取小。该更改没有接入mode9或发布新镜像，已用机069的1A预算不变。

16个新真实消费者预算情形与既有完整adapter-policy事务/丢ACK/曲线降档/拔插回归ASanUBSan通过。使用原OS4实际regulation及curr_max回调作本地指令核对，电池4A票在JEITA15600mA候选下仍聚合为4000mA；没有以此算术结果宣称充电器真实电流或90W。来源为原厂Min票的实际回调和现有适配器预算契约；原二进制和私有证据留本机。
