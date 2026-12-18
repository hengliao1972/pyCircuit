# 外接黑盒模块（ext_module）

用户以 TOML 清单 + 自有 C++/Verilog 代码接入 pyCircuit：IR 用 `pyc.ext_module` 声明
符号，实例化复用 `pyc.instance`（callee 指向该符号）。

## 清单

```toml
[module]
name = "ext_dct8"   # 全局唯一；即 C++ 类名与头文件名（ext_dct8.hpp）
auto_cut_comb = true  # 可选：用 Yosys 分析 [backends.verilog] 文件，把无同拍组合路径的 输入→输出 对并入 comb_cut
[[ports]]           # 每端口一条，顺序即端口顺序；dir ∈ in|out|clock|reset
name = "in"
dir = "in"
width = 64          # 1..4096
[[ports]]
name = "out"
dir = "out"
width = 64
[comb_cut]          # 可选：key=输入端口，values=输出端口；表内各对视为中间有寄存器
in = ["out"]        # 不建同拍组合边（反馈回路不再被判组合环）；未列出的对仍视为组合直通
[backends.verilog]
top = "dct8"        # Verilog module 名，缺省 = name
files = ["dct8.v"]  # 用户 .v，构建时并入 verilator_manifest 的 sources
[backends.cpp]      # type = "source"：files 自动进链接，header 目录进 include 路径
files = ["dct8.cpp"]
header = "ext_dct8.hpp"
```

## MLIR

```mlir
pyc.ext_module @ext_dct8 {function_type = (i64, i1) -> (i64), verilog_top = "dct8",
    arg_names = ["in", "valid"], result_names = ["out"]} : (i64, i1) -> (i64)
%y = pyc.instance %x, %v {callee = @ext_dct8, name = "u_dct"} : (i64, i1) -> i64
```

`[module] auto_cut_comb = true` 时前端调用 Yosys（`hierarchy -top; flatten; proc; memory -nomap`）分析这些 Verilog：对每个输出端口求同拍组合依赖的输入集合，不在集合内的 输入→输出 对自动并入 comb_cut，与 `[comb_cut]` 手写项取并集；缺省为 false。判定只切确定没有同拍路径的对：寄存器 Q 不依赖同拍的 D/时钟/使能/同步复位，但异步复位、异步装载输入到 Q 仍算依赖；同步读口与写口不建边，异步读口只依赖读地址/读使能，写口异步时整个存储器按依赖全部输入处理；latch、三态等其余单元按全部输入→全部输出处理。Verilog 顶层端口（名与位宽）须与 `[[ports]]` 一致。无法分析时（PATH 中无 yosys、Yosys 报错、端口不一致、含 inout 或 `$anyconst` 类单元）不并入任何对并打印 `WARNING`，保持全直通。

comb_cut 作为 `pyc.ext_module` 的字典属性 `comb_cut = {"in" = ["out"]}` 降到 IR；CombDepGraph（comb-cycle/逻辑深度/调度）按它跳过对应输入→输出边。

verifier（PYCOps.cpp）：key 必须是 arg_names 中的输入端口、values 必须是 result_names 中的输出端口；arg_names/result_names 必须与 function_type 的 arity 一致；
pyc.instance 的 callee 可指向 func.func 或 pyc.ext_module，操作数/结果类型必须与该签名逐项相同。

## C++ 组件契约（与生成模块相同的 3 动词）

```cpp
struct ext_dct8 {                 // 类名 = [module].name
  pyc::cpp::Wire<64> in;          // 每端口一个成员，名字与清单一致
  pyc::cpp::Wire<1> valid;
  pyc::cpp::Wire<64> out;
  void eval();                    // 组合读；父模块输入指纹未变时跳过
  void tick_sample() {}           // 每步采样；无状态模块给空体
  void tick_commit() {}           // 每步提交；无状态模块给空体
};
```

父模块把 ext 实例当普通子模块调度，只发上述三个动词。trace/probe 不进用户 ABI——C++ 父模块
生成码按端口名自己发 `tb.vcdTrace`/`reg.addWire`（Verilog probe manifest 暂不覆盖 ext
端口），用户类不必实现 `pyc_trace_vcd`/`pyc_register_probes`。**无输出端口的 ext** 因结果全未
使用会被 dead-instance 消除（与普通子模块同构）；需要保留其副作用时给 instance 加
`pyc.debug_keep = true`。ext 一律按有状态处理：每次 `tick_commit` 后父模块强制失效输入
指纹缓存，下一拍必重调 `eval()`。时钟模块的 `dir="clock"`/`dir="reset"` 端口每拍绑定，
运行时每周期 posedge 与 negedge 各调一次 `tick_sample()`/`tick_commit()`，必须自己
记录上次 clk、只在 0→1 沿推进（`rst` 按同步复位处理）。

## 仅提供 Verilog

清单没有 `[backends.cpp]`、只有 `[backends.verilog].files` 时，`pycircuit build` 用 Verilator
`--cc` 把 Verilog 编成 C++ 模型，并生成同名适配类（3 动词 ABI）：`eval()` 驱动数据输入并求值，`tick_sample()` 锁存数据输入，
`tick_commit()` 写入时钟并求值（上升/下降沿各一次，保留 Verilator 边沿语义）。构建时校验清单端口与
Verilog 顶层的名字/方向/位宽，不一致报 `DesignError`；需要 verilator ≥ 5。>64 位端口按 32 位字与 `Wire` 互转。
Verilog 内部有寄存器的模块需自行写 `[comb_cut]`。不支持 inout、多时钟、DPI。示例见 `designs/examples/ext_dct8_vl/`、`ext_acc128_vl/`。

## 双后端与运行

- **C++**：`[backends.cpp].files` 由 `pycircuit build` 发现后写入 `ext_sources` 并进链接。
- **Verilog**：实例化名 = `verilog_top`；清单 `[backends.verilog].files` 列出的用户 `.v`
  由 `pycircuit build` 自动并入 `verilator_manifest.json` 的 sources，所在目录进 include path；
  ext 不内联/flatten，深度/时钟域检查在边界停止。

前端：`from pycircuit import ext as extmod`，
`y = extmod.instance(m, "ext/ext_dct8.toml", name="u_dct", in_=x, valid=1)`；端口按名绑定
（`name` 或 `name_`），int 自动成常量，缺/未知端口抛 `DesignError`；单输出返回 `Signal`，
多输出返回 list。示例见 `designs/examples/ext_dct8/`。

```bash
PYTHONPATH=compiler/frontend PYC_TOOLCHAIN_ROOT=.pycircuit_out/toolchain/install \
  python3 -m pycircuit.cli build designs/examples/ext_dct8/tb_ext_dct8.py \
  --out-dir /tmp/pyc_ext_dct8 --target cpp --jobs 8
/tmp/pyc_ext_dct8/cpp_build/build/pyc_tb     # → OK
```
