# 035：ICL软件投票与独立停用确认

当前OS4 SoCCP的GET2008读取iusb0_tot聚合器的结果缓存，不读PMIC寄存器，
也不读取本方HLOS client的独立票。已捕获固件证明operation0为无符号Min，
原厂DefaultResult=100，但初始化result=-1；因此ffffffff仍是无效结果，不能
当作默认100。SET2008固定Type1/hlos client，负值不会撤票；当前没有已证的
MCA Type0撤票接口。原始固件/指令仅留本机，见out/stock-soccp002/firmware-property-contract.json。

035仍使用同一mode5状态机、broker和原期限。收到本次有效WRITE ACK后，GET
返回有效且不高于请求的预算即记录为聚合限流；较低预算不重复提交同一票，
也不把与基线或目标不同的聚合值误作本方所有权消失。0为有效软件预算，但
阻止普通配置/增加并走实际停用；ffffffff保持不可用，未增加默认值兜底。
若监测到有效预算超过本方限制，停止并补偿，不重复原设置。

退出先沿原路径读回enable0并取得两组新的非充电状态/BQ电流≤150mA，再降低
FCC，并对本方ICL提交正100票、确认有效Min结果≤100。明确保留100票，不声称
撤票或恢复原独立client。正常ICL配置ACK丢失时只能停止并一次补偿为100；
若这次100票ACK也丢失，聚合值即使为100也不证明本方效果，保留owned/错误，
不重发。FV仍沿已有charger接口和单独读回处理，不用ICL规则替代。

该具体原厂ICL callback丢弃底层USB接口status，软件ACK/GET不能单独证明PMIC
实际降至100。provider9及S1明确标注firmware_min_aggregate、保留的请求值、
withdrawal_supported=false/hardware_limit_readback=false。设备停用依赖上述
独立实际读回和测量；软件预算、硬件观察、正常返回及Android保护分别验收。

034的固件ITERM保留、PACK整摄氏度和同适配器type11 PM新挑战保持；其原生及
全部14项电脑资格已通过，未上机，因为本增量修正了已发现的ICL清理消费者。
035电脑只补Min夹紧、零/无效、ACK丢失、停用独立性和真实worker的夹紧条件
活跃PM；已验认证、9V、ADC、被动PM及未变原语不重跑。035通过必要目标/
签名/严格预链接/封包和113工具部署后只排新正常5V/清理及活跃PM窗口。
原GPU015/USB829、两项固定复位0、17/只读27根/现有Data代际和原payload范围
保持，整个电源/完整温控/PPS/直充/FFC/条件90W目标仍继续。
