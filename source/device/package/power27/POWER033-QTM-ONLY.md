# 033：只补第二连接器高阻配置与启动日志

032b已在真机取得主连接器raw27835/Celsius×1024=32307/31.54°C，并完成实际清理、正常返回及保护后验。第二通道在写转换配置之前返回EACCES13；GPIO前置状态/访问仍需区别。第一通道不重复测试。

N0实际pinctrl6c9声明PMH0101 GPIO2 normal/high-impedance。原厂SM8850 pinctrl驱动以EN_CTL46 bit7=0实现高阻。033只在EE0明确拥有GPIO2时保存原字节、清bit7并读回；ADC结束/已静止后恢复原字节并确认。普通SPMI写入口仍禁止GPIO流量。未知写完成、GPIO所有权改变或其它位改变保留资源及错误，恢复写不重复；只轮询同一命令并读取已恢复状态。未取得所有权时不提交GPIO命令。

`nezha-power-adc=2`只调用第二通道，保留原mode5/auth0/PACK1/log1。启动结果仍是gen0/T1，不参与连续温控；不新增认证、普通5V、9V、PM、PPS或泵动作。32b主连接器证据、025认证/固定9V和027被动PM沿用。

032b首条ADC日志因日志phase1拒绝入队而丢失，USB仍保留。本增量让已初始化队列在phase1接收，由原日志线程写到文件；VFS打开失败仍为真实错误。现有VFS模型新增10/11/12场景覆盖启动入队、文件失败和停止后拒绝，ASan/UBSan及独立CRC通过；旧代码对应的启动反例保留。GPIO真实生产函数10个场景与Native调用4个新增场景已通过，原NTC65536点/普通充电/旧Runtime/主通道测试没有重跑。

Native ABI、GPIO实际EE0所有权及第二通道读数仍待本候选目标构建和真机，未升连续温控或主包。原GPIO寄存器位为事实复用，未复制GPL驱动实现；固定参考b5a4d4a6的drivers/pinctrl/qcom/pinctrl-spmi-gpio.c保留本机。
