# 执行服务与指令覆盖

[配置入口](README.md) · [instructions.yaml](../../../configs/spr/instructions.yaml) · [x86 功能](../doc/x86.md) · [执行时序](../doc/execution.md)

表中 `execution.services` 给出执行资源，`families` 给出族内动作，`instructions` 只列具体编码的覆盖。要找全部适用形式，查 [spr_instructions.py](../../../src/arch/x86/spr_instructions.py) 的 `BINDINGS`。XED 形式是精确名称，不能靠助记符前缀匹配。

## 从形式读到动作

1. 以 XED 形式和操作数字节数查 `BINDINGS`，得到族、适用动作及各自资源域。源码中的宽度 0 表示通用绑定，指定宽度的绑定再补充或覆盖它。未列入绑定的形式沿用 ISA 服务。配置不能凭空增加动作、依赖或功能成员。
2. 按动作名取 `families.<族>` 默认值，合并 `instructions.<形式>` 的公共项，再合并该形式下的宽度项。显式宽度键只能是 1、2、4、8 字节，同一宽度不能重复。嵌套映射逐叶合并，列表整体替换。未知族、形式、动作、无适用绑定的宽度在解析时拒绝。
3. `_compile` 以资源域取服务和数值。一个形式可能展开为取数、计算、写地址和写数据多个动作。[install](../../../src/arch/x86/spr_instructions.py) 在本次板级配置内合并动作名、宽度、服务、端口、延迟和输入输出边等字段完全相同的规则。每个译码器仍逐个核对 XED 形式和功能成员，在私有索引中引用同一份只读规则。[动作检查](../../../src/cpu/instruction_action.cc)还核对实际输入、输出和效果覆盖，绑定错误不能靠增加延迟消除。

要从 `config.ini` 查某条指令，在该核的 `decoder.actions` 中沿对象引用找到规则，按 `form` 列表中的完整形式名、`operandBytes` 和 `action` 判断。对象挂在第一个详细译码器下面，其他核不重复创建。先修改单个形式的覆盖再重新装配，分组会随解析结果变化。端口、队列和下次接纳时刻始终由各核分别保留。

## 服务与间隔

| 位置 | 取值与作用 |
|---|---|
| `execution.services.<服务>.ports` | 非空、不重复的 0 至 11 号物理端口。动作显式给出的列表在服务声明了端口时须为其子集 |
| `latency` | 普通服务要求正整数核心拍。表示标称结果延迟，实际 Load 等待 LSQ 回复 |
| `interval` | 正整数拍，表示重新接纳间隔，普通流水服务缺省 1。共享物理端口逐拍互斥。间隔由每核的服务、端口二元组记录。动作和普通指令若使用同一服务的同一端口，就共享这个间隔 |
| `ACTION_ONLY` | `scalar_convert`、`shuffle`、`double_shift` 仅给端口和间隔。延迟由动作给出，不再生成一份独立物理服务 |
| `NON_PIPELINED` | `integer_divide_step` 和 `fp_long` 在解析时设为非流水。其他服务的可用时间还可能受[除法器](../doc/execution.md#除法器的占用与输出)等共享资源限制 |

`ACTION_SERVICES` 在配置时把计算域短名换成服务名。例如显式 ADD 的 `alu` 和普通双输入 LEA 对应同一 `integer_alu`。查 [FUPool](../../../src/cpu/o3/fu_pool.cc) 时，`unitLanes[unit][port]` 是这个服务下一次能用该端口的最早核心拍。共享端口的其他服务仍各自计时。切换模型时会重置这些时刻，各核独立持有。`o3.executionPorts.issueInterval` 统一约束普通整数执行通道的接纳间隔，各通道分别维护下一次可接纳的时刻。

`executionFUPool.instructionGrants` 对显式计算按解析后的名称归类。读取授予统计时按服务名匹配。原生动作的统计名可以代表一组服务，如 `fp_pipeline`，消费间隔仍按具体操作选中的服务。

原生域 `integer_alu`、`load`、`store_address`、`store_data`、`fp_divider`、`fp_pipeline`、`mmx_state` 在动作层共用 `ports`、`interval`、`publishAt`，省略时由原生服务处理。独立的 `store_data` 还可以给出下述折叠输入增量。`STMXCSR_MEMd` 的 `rdval` 和 `mov` 使用整数 ALU 原生服务，具体端口与等待见动作表。三个分配槽对应四个执行动作，提前读取后在提交前核对完整 MXCSR，受限路径的队首授权见[状态写](../doc/store.md)。合并写要同时取得 `store` 和 `store_data`，缺其中一项都不会占掉另一项。拆开时 `store_address` 与 `store_data` 分开授予。两种写共用数据端口的下次接纳时刻。

## 输出与特例

显式计算动作要在 `edgeLatencies` 与 `publishAt` 间选择一种结果定义。[TimedAction::processFixed](../../../src/cpu/o3/inst_queue.cc) 在读点成功时确定期限。`executionCycles` 是从该读点起算的最短执行时间，默认 1 拍。`publishAt` 给统一发布拍偏移。边表按输入角色、输出角色给正整数核心拍。对单个输出来说，各输入到该输出最早可达时刻与最短执行期限取较晚值。输入未到时的重试见[读点复查](../doc/scheduler.md#为什么允许提前唤醒)，多个输出各自的可用时刻见[独立结果与端点](../doc/execution.md#独立结果与端点)。

部分 `alu` 动作还要看[输入的物理版本](../doc/rename.md#有哪些计算可以留在-rename)。任一参与启动的实际输入带有重命名折叠的偏移时，`foldedInputCycles` 加到读点成功后每个输出的原期限，`foldedIssueCycles` 在授予时加到所选服务通道的接纳间隔。两项均为非负整拍增量。多个源都符合也只加一次。共享物理端口的其他服务仍按原间隔仲裁。

| 动作 | 适用范围与证据边界 |
|---|---|
| `SHLX.shlxvalue` | 数据和计数都参与判定。族默认覆盖 32、64 位的寄存器与内存形式。从 64 位寄存器探针推广到其余形式属于外推。内存读仍走独立的取数动作 |
| `RORX.rorxvaluei` | 只作用于旋转动作。与 SHLX 相同，接纳增量近似独立链和混合流的吞吐。同拍执行多个动作的分布仍有偏差 |
| `ROR.rori` | 限 `ROR_GPRv_IMMb` 的这个动作。寄存器值与标志一起延后，未独立辨认标志延迟 |
| `SHRX.shrxvalue` | 依赖链约束数据输入。对计数输入采用相同增量属于外推 |

后两项缺少独立吞吐约束，保留基础接纳间隔。四项的结果增量都只影响实际读到折叠版本的动作。单独改变产生偏移的 LEA 的延迟会同时影响其他消费者。

独立的 `MOV.memory_store_data` 在[服务授予](../../../src/cpu/o3/fu_pool.cc)时检查实际物理输入及其片段。存在折叠偏移时，`foldedInputCycles` 将写数据完成推迟 2 拍，接纳间隔仍为 1 拍。偏移数值为零也可能保留这一版本。写地址、先行查询和未折叠的寄存器复制不加这段时间。

数据准备完成后，读还须满足 `lsq.storeForwardingLatency` 和适用的写地址下界。[通用转发规则](parameters.md)保留，正式路径表为空。

- `PADDB_MMXq_MMXq.packed_add` 以 p0、p5 替换端口列表，并把旧目的到结果的边从 1 拍改为 9 拍。另一条 `source → result` 仍继承 1 拍。内存源形式只有端口覆盖，还要等数据。
- `CVTSD2SS.scalar_convert` 的 `sourceToResult` 给出包含合并的总计 5 拍，不能同时写显式边。扣去 `scalar_merge` 的 `converted → result` 1 拍，得到转换 4 拍。两段各自要满足最低执行时间，旧目的晚到或 p5 被占用仍会延后合并。
- `SHLD_GPRv_GPRv_IMMb` 的 `sldimmediate` 把旧目的、第二源和保留状态分别连到寄存器结果、CF 及其他标志。各边和最短执行时间都默认为 3 拍，与统一发布时刻相同。只改 `old_destination → carry` 就能单独改变晚到旧目的对 CF 消费者的影响。掩码由 [regop.isa](../../../src/arch/x86/isa/microops/regop.isa) 从功能输入生成，包含 16 位合并与计数为零时需保留的标志。内存和 CL 形式没有这项覆盖。
- `MULX` 的低半结果可以先发布，32 位形式单独约束 `product_high` 的端口。两个目的别名和故障属于[指令语义](../doc/x86.md#mulx-的两个结果)。`PAUSE` 的进入、退出端口也只解释动作，自身等待另见[顺序服务](parameters.md#访存写发布与顺序服务)。

查 `IMUL` 时还要区分操作分类名和实际服务。沿 [64 位双操作数 IMUL 的解码与服务](../doc/x86.md#从形式找到执行服务)可核对为何这里使用 `integer_slow`。
