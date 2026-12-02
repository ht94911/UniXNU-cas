# POWER101：保留原PM和用户电源输入，再完成DCS

099/source068b259实机停在彩色日志页，未到Logo或桌面，未接原装充电器。67.179s DCS on完成但requested0/powered1；120.544s原用户on后queued1/pending0，requested仍0。原显示kickSwap在requested0时退出。USB与电源worker能响应不代表显示可用。099已单CFG4正常worker/log收尾，一normalXNU只有queued、60秒未返回；随后机器实读Android/root并完成保护/日志/collector退出于2026-11-19 05:52:33北京释放，具体恢复原因未知。

原24A446函数与常量已实际执行32场景：slot241/action365的队列consumer写powered-only；原PM155的device非空分支写requested-only。099把两个原字段当作请求与硬件结果接反，并用硬件完成覆盖原powered，导致初始PM没有更新requested。原38gate/action/apply抽象场景没有执行consumer和PM输入常量，漏了这一回归。

101保留原PM155及原consumer，state315只根据原requested与powered两个输入排现有DSI任务。任一输入off时目标off；真实DCS完成只更新自有confirmed，不改两个原输入。PM回调在同原workloop先执行原155写requested，再等待同DSI任务；只有实际PM在等才ACK，用户off不另提交PM。运行中反向请求沿同timer串行完成最新目标。screen getter核原admission/pending、两个输入的有效目标与真正DCS完成和物理brightness0，亮度0而两个输入on仍报告on。

逻辑来源：原iPhone14,4/24A446的PM155/action、consumer365/常量及apply375；现有GOP/IOKit/nezha背光DSI和099失败/stop处理。没有改充电core/Runtime、原SIC温度公式、PPS/APDO/认证、双电压/双主输入或16秒drain；没有混100独立启动等待WIP。原379slots/PAC315/0x1dd8实例及全部固定target保留。开工fetchmain519d802与myron-nextf1a1bfe，既有pandora/Pagani/fairlady/cas/umi路径没有可替代N0完整桥。

验证：旧099用相同requested0/powered1新输入明确失败；101实际生产方法提取22ASanUBSan场景过，含初PM启动、useroff/on、系统domainoff/on、保存亮度、反向串行、未知/拒绝/失败/超时/stop与SIC5A→动态12.4A→亮屏5A。原consumer/PM/action/apply与原只读常量32指令场景过（PAC隔离，不能当Mac目标资格）。原充电266/58worker同源证据保留，19actualcontinuous复用099。新Native/PAC/strict/单八核/Windows/113资格和可见启动、真实off/原装180秒仍待。

唯一实时入口：`/mnt/i/Code/UniXNU-nezha/docs/IOS27-POWER-STATUS.md`。原私有字节和设备原始证据只留本地、不进源码库/CI。本文件描述源码候选，不能当快充通过。
