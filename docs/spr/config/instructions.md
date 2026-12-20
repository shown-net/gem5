# 执行服务与指令覆盖

[配置入口](README.md) · [instructions.yaml](../../../configs/spr/instructions.yaml) · [x86 功能](../doc/x86.md) · [执行时序](../doc/execution.md)

表里有 40 个服务、230 个族默认项和 105 个显式形式覆盖。最后一个数只统计 `instructions` 下有数值差异的键。要找全部适用形式，查 [spr_instructions.py](../../../src/arch/x86/spr_instructions.py) 的 `BINDINGS`。XED 形式是精确名称，不能靠助记符前缀匹配。

## 从形式读到动作

1. 以 XED 形式和操作数字节数查 `BINDINGS`，得到族、适用动作及各自资源域。源码中的宽度 0 表示通用绑定，指定宽度的绑定再补充或覆盖它。未列入绑定的形式沿用 ISA 服务。配置不能凭空增加动作、依赖或功能成员。
2. 按动作名取 `families.<族>` 默认值，合并 `instructions.<形式>` 的公共项，再合并该形式下的宽度项。显式宽度键只能是 1、2、4、8 字节，同一宽度不能重复。嵌套映射逐叶合并，列表整体替换。未知族、形式、动作、无适用绑定的宽度在解析时拒绝。
3. `_compile` 以资源域取服务和数值。一个形式可能展开为取数、计算、写地址和写数据多个动作。每个译码器持有自己的动作对象。[动作检查](../../../src/cpu/instruction_action.cc)还核对实际输入、输出和效果覆盖，绑定错误不能靠增加延迟消除。

## 服务与间隔

| 位置 | 取值与作用 |
|---|---|
| `execution.services.<服务>.ports` | 非空、不重复的 0 至 11 号物理端口。动作显式给出的列表在服务声明了端口时须为其子集 |
| `latency` | 普通服务要求正整数核心拍。表示标称结果延迟，实际 Load 等待 LSQ 回复 |
| `interval` | 正整数拍，表示重新接纳间隔，普通流水服务缺省 1。共享物理端口仍逐拍互斥，各资源域的下次可授予时点另计 |
| `ACTION_ONLY` | `scalar_convert`、`shuffle`、`double_shift` 仅给端口和间隔。延迟由动作给出，不再生成一份独立物理服务 |
| `NON_PIPELINED` | `integer_divide_step` 和 `fp_long` 在解析时设为非流水。其他服务的可用时间还可能受[除法器](../doc/execution.md#除法器的占用与输出)等共享资源限制 |

`ACTION_SERVICES` 将计算域映射到服务。原生域 `load`、`store_address`、`store_data`、`fp_divider`、`fp_pipeline`、`mmx_state` 在动作层仅允许 `ports`、`interval`、`publishAt`，省略时由原生服务处理。写数据服务使用 p4、p9。合并写要同时取得地址和数据服务，拆开时分开授予。

## 输出与特例

显式计算动作要在 `edgeLatencies` 与 `publishAt` 间选择一种结果定义。`executionCycles` 是从授予起算的最短执行时间，默认 1 拍。`publishAt` 给统一发布拍偏移。边表按输入角色、输出角色给正整数核心拍。对单个输出来说，各输入到该输出最早可达时刻与最短执行期限取较晚值。输入未到时的重试见[读点复查](../doc/scheduler.md#为什么允许提前唤醒)，多个输出各自的可用时刻见[独立结果与端点](../doc/execution.md#独立结果与端点)。

- `PADDB_MMXq_MMXq.packed_add` 以 p0、p5 替换端口列表，并把旧目的到结果的边从 1 拍改为 9 拍。另一条 `source → result` 仍继承 1 拍。内存源形式只有端口覆盖，还要等数据。
- `CVTSD2SS.scalar_convert` 的 `sourceToResult` 给出包含合并的总计 5 拍，不能同时写显式边。扣去 `scalar_merge` 的 `converted → result` 1 拍，得到转换 4 拍。两段各自要满足最低执行时间，旧目的晚到或 p5 被占用仍会延后合并。
- `MULX` 的低半结果可以先发布，32 位形式另给 `product_high` 指定 p0、p6。两个目的别名和故障属于[指令语义](../doc/x86.md#mulx-的两个结果)。`PAUSE` 的进入、退出端口也只解释动作，自身等待另见[顺序服务](parameters.md#访存写发布与顺序服务)。

查 `IMUL` 时还要区分操作分类名和实际服务。沿 [64 位双操作数 IMUL 的解码与服务](../doc/x86.md#从形式找到执行服务)可核对为何这里使用 `integer_slow`。
