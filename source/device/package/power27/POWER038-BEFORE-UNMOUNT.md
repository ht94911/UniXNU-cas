# 038：卸载前完成电源收尾

035实际USB尾部证明：Data在1479.042～1479.262秒卸载，随后日志worker报
ENOENT；电源drain在1480.560秒以state12/owned0/pending0完成，正常关机ACK
随后完成。Data记录缺S1/footer，不能凭截断的第一份非充电样本否定真实停用。
也不需要扩drain期限：实际约4.58秒，原mode5预算为12秒。

038沿同一电源worker完成控制、ADC/板级清理、S1和日志关闭。新的
`nezha_power27_prepare_shutdown()`只请求现有stop并等待实际workerExited，
不另跑drain、不创建线程、不重发清理。未启动/已退出返回0；等待使用原
控制阶段预算＋日志2500ms＋原50ms tick，未退出返回ETIMEDOUT。已退出失败
仍返回0以继续原正常关机，日志和CRC成功分别由其原状态记录。

device的正常XNU关机补丁在StageRootUnmount和首次vfs_unmountall之前调用
该接口，USB返回与Settings关机共用。仍在执行的owner阻止依赖的卸载，保留
原错误；不增加RB_QUICK、PSCI、复位定时器或重试。原process/DE XT两阶段、
SystemOS分类和Data代际保持。该补丁属于选中电源archive的038设备配方。

Runtime原来把日志phase3错误也视作完成，导致ENOENT后仍报lifecycle5。
现在只有phase4/error0表示日志成功关闭；phase3保留errno，缺errno则EIO，
未确认终止为ETIMEDOUT，已经确定的drain/ADC/board错误保持优先。对已实际
退出worker的最终PowerSource关机ACK保持原流程。

默认mode5/auth1/PACK1/ADC0/TSENS0，与035正常5V测试对应。037的连续双
连接器和55TSENS代码保留，原037固定镜像已排队进行温度真机；本增量不重复
单次ADC、温度、9V、被动PM或原积分算法验证。正常5V实现和限流预算未改。

新增资格为当前真实函数/worker16种情况及实际补丁块2种情况；原对象和
已有测试证据沿用。接下来须真实Native/新增BSD调用与电源导出ABI、严格
预链接/封包，并在新正常关机现场确认S1/footer/CRC以及Data卸载顺序。
035原件、异常、独立USB停用证据和169697B未验CRC日志全部保留，不补写
footer或把诊断积分转为充电验收；安卓/root/17/只读27根/Data1/原payload
extent保护和两项固定复位0保持。
