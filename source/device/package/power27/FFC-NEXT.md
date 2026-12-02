# N0 FFC 曲线与原 BQ 易失模式的同线程适配

选定紧凑 `nezha-power=10`（内部mode9/FFC1；也可显式 `nezha-power=9 nezha-power-ffc=1`）时，原有单线程先在已验证主电池、完整日志和已核实身份下完成一次 BQ003f 关闭事务，建立命令完成后的软件模式缓存。PPS、温区和五张ATL曲线允许充电，并且现有所有者已确认泵运行之后，才执行003e开启；正常配置默认FFC0。`fg_get_one_fastcharge_mode` 的原模块指令只读软件字段，故日志的mode_valid代表事务完成，没有宣称硬件模式独立读回。

原事务为 reg3e 的003e/0100或003f/0000，随后 reg60 的c0/06和100ms等待；复用既有BQ/GPI资源与关断。未知初始状态不能开启；003f实际成功后才有效。认证进行中和相同缓存无动作。失败开启只沿一个关闭事务补偿，失败关闭不重发，未结束的所有权保留并阻止错误的PM完成。

FFC曲线采用本机同版N0 FDT，五温区18–23、23–25、25–35、35–40、40–48，24行电压/电流及所有ffc_stage数组跳过阶段1。带实际stage数组执行96个原厂ARM64边界逐项一致，电流等于current_min仍为CV，低于才进入下一CC；正常曲线入口保留。JEITA在已完成开启后采用五4530mV终止档和722/787/918/1509/2230mA终止电流，热区仍4060mV/3280mA，这张表的主buck电流仍4A，本候选另保留4A电池实验预算。输入请求继续按2:1为2A、4:1为1A和当前300秒期限执行；曲线不会单独提高电流预算。

认证撤销、故障、数据陈旧、源变化、温区退出、停止日志、正常关机与泵停都沿既有worker撤销FFC。发送前调用真实pump资格，PPS ACK后继续要求两组新PMIC/CP电压测量。P1/S1/T1和现有provider9显示事务状态，使用已有日志，无第二线程或独立trace设施。

电脑验证：29控制组/178场景包含10实际worker FFC（之后补MCA失联撤销场景），12真实bus模式事务，6Board和12真实bootstrap入口，正常32worker/19pump/6adapter/6buck-CV、当前diagnostic与2048B含FFC回执均ASan/UBSan通过。重新跑当前旧stock测试发现固定069和新树同一热停后恢复失败；现只在实际enable1时做运行ICL/电流检查，停充阶段先走原限额确认与启充，stock-policy/firmware已过。

来源是本机保存的同版 bq27z561.ko（674f0657）/quickchg.ko（7f0577b8）、原N0 FDT与公开MCA函数互证，原私有件仍留本机。上游UniXNU0c1bac3与myron-next f1a1bfe已fetch，实际GPU015运行依赖保持固定。当前是已验证电脑源码；原生/封包/本机与113入口全部完成前不排队。原装充电器的真实CV/FFC调节与90W可比功率验证待人工接线，保持后移。

同机原模块还确认JEITA的电流票写 `buck_charge_curr`，quickchg的独立 `curr_max` 由thermal/channel/adapter/jeita票汇总；不能把JEITA4A称为全泵路径的原厂电流上限。当前4A实验预算未提高，完整quickchg电流合票仍按真实来源后续接入。已合入原消费者输入按battery/ratio取小与系统Charging投影；同采样泵运行时充电状态有效，停泵/失效后撤销，原主buck字段保留。

紧凑入口保持原参数仅把9改10，1009B不增加参数区；13个真实bootstrap涵盖mode10启用、非法配置拒绝与默认普通路径。MCA失联时不等待远端通道复原，原BQ所有者仍可完成FFC关闭；首次003f也要求当前完整日志。

070真机资源bind0后公开nezha_power27_start拒绝mode10，电源线程和日志未启动；该轮正常后验释放，不能作FFC成功。071公开入口仅在真实mode9/FFC1 binding已准备后映射10→9，9个直接公共start/线程创建用例过；后续完整线程/注册与真机补验证。

071额外以真实PE_parse_boot_argn(mode10)→nezha_power27_start→原kernel_thread_start回调驱动现有完整worker，正常CC/CV与显式停止两种，PPS新确认/FFC开启关闭/日志及exit0通过；没有以直接调用worker替代公开入口。

原NORMAL-SIC-BAT热电流递推按完整新鲜八输入计算，15核心资格/27原阶段迟滞/48原递推切片一致；当前输入沿真实CHARGER派生数值，未单独提升电流预算。

热档恢复沿原SIC callback：温度退到所有触发以下后恢复软件默认22000000µA，单纯软件票；仍受当前4A实验预算/通道/能力取小，不作为实流或升档授权。

072接入原publish_board和现有mode9worker：只有mode10/FFC1+八输入路径开启本地SIC电流票；计算由真实epoch/attachment/generation绑定的完整新样本产生，既有BQ和Gen4ADC原采样继续。软件票初值沿原disconnect清0，计算后同线程publish完成的票作下一轮previous，不以主buckMCA_FCC代替它。无新增硬件属性、线程或trace。

实际请求预算取min(原4A实验上限, 原热电流票)，按2:1或4:1换算到输入并50mA量化；降票使旧请求先沿原停泵、100mA、5V、mode恢复收尾，旧增量不得延续。≤1500mA、样本缺失/陈旧、错误/源变化撤销该路径的升压资格；默认普通mode8/9无FFC配置不消费此票。P1与现provider9发布计算值、阶段和时间，FFC及Data边界不变。

电脑验证覆盖原15核心输入、当前control重复代只积分一次/源重置/有效0和未提供状态、六真实Buck倍率与50mA预算、四个从公开start驱动同一worker的完整温控场景（正常CV、限额下降、缺输入、源变化）及当前2048B诊断；旧11FFC/2publicstart/9compact入口保持。原27阶段迟滞/48阶段递推/24独立切片证据按未变算术复用。072尚未原生或真机，当前071完整67CRC/S1/14712退出22:49:49UTC闭环是上一轮独立证据。

073限制语义补齐：允许已确认的较低PPS请求持续位于当前热限额内（750mA输入在3000→4000mA电池票放宽时保持，不主动升档/停泵）；下调到不能支持原请求、非法50mA量化、无效/陈旧采样仍沿原退出。P1和provider9的热票valid使用当前TTL/epoch/attachment和PM运行状态，保存历史计算值不冒充现效。已处理新局部shadow警告。四个真实Buck阈值、完整热worker/旧FFC/当前snapshot及2048diagnostic、实际publishing TTL/PM/link四状态通过；source尚未Native/phone。

074独立结束入口：通过现有provider9 CONFIG arg0=4请求原worker结束，Runtime只复用nezha_power27_stop设stopRequested，原worker执行一次pump/FFC drain、ADC/board退出和log stop。queue回执不是结束证据，电脑端必须等lifecycle5/logphase4/error0并核原完整file CRC后再正常OS关机。无新增线程、寄存器或块范围；config0–3和原PM语义保持，provider仍9/version1/2048B。

来源是已有038 before-unmount owner/073原Runtime停止函数与日志机制。073原装100W/原装线本机实测有FFC开关285s和4:1/input1A/31完成调压，起始SOC94后到96、只见CC4/6/8；末4523mV低于原FFC4524门槛，300s试验到期后停止，不能代表满电判定或90W。原log573232B/1490条缺CRC footer和S1，完整验收未过；USB关机前DIAG失败确认命令未发送，人类Settings正常关机回安卓、机器后验和55700退出通过，但日志未记录worker结束。074先验证显式结束后落盘，不改4A预算、原电压/电流/温区、300s期限或曲线，不以本轮高SOC问题新增升档。

电脑资格涵盖实际finish请求8状态/4完整FFC流程，oldFFC11/PM4/原shutdown16保持，2048diag及当前thermal有效位消费者通过；日志模型长文件/限额尾、原单数据CRC/count独立核定。近满profile对37°C/4523→4524mV/2231mA与1509/1508mA沿原边界区分CC8与CV9，无人为阈值放宽。实际Native/真机结束与CRC依旧待。
