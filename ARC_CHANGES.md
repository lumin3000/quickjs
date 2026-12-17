# 相对官方 QuickJS-NG 的全部改动

基线：官方 QuickJS-NG v0.18.0（`d7215b0`）。本文只列出本仓库与基线不同的地方。
完整差异用 `git diff v0.18.0 HEAD` 查看。

## 1. 内部协程（JSCo）

宿主持有的协程：挂起时不保留原生栈，帧存放在堆上。

新增文件：

- `quickjs-co.inc`：堆帧、调度、`JSCoNew` / `JSCoResume` 等实现。由 `quickjs.c` 包含。
- `quickjs-co-c.inc`：C 续延函数（`JSCoNewCFunction` 及其动作）。由 `quickjs-co.inc` 包含。

`quickjs.h` 新增接口：

- 协程：`JSCoHandle`、`JSCoState`、`JSCoResult`、`JSCoNew`、`JSCoResume`、`JSCoGetState`、
  `JSCoCurrent`、`JSCoDestroy`、`JSCoSetLimits`、`JSCoNewYieldFunction`。
- C 续延：`JSCoActivation`、`JSCoEvent`、`JSCoAction`、`JSCoInput`、`JSCoNewCFunction`、
  `JSCoReturn`、`JSCoThrow`、`JSCoThrowPending`、`JSCoYield`、`JSCoCall`、`JSCoPCall`、
  `JSCoSetSlot`、`JSCoGetSlot`、`JSCoSetOpaque`、`JSCoGetOpaque`。

`quickjs.c` 的改动：

- 新增两个内部类 `JS_CLASS_CO_YIELD`、`JS_CLASS_CO_C_FUNCTION`，插在 `JS_CLASS_C_CLOSURE` 之后，
  其后的内部类编号顺延。
- `JSRuntime` 新增协程字段（`co_slots`、`co_current`、`co_runtime_id` 等）。
- 新增结构 `JSCoFrame`、`JSCo`、`JSCoCRecord`、`JSCoActivation`、`JSCoSlot`。
- 解释器主体改名为 `js_co_interpret`，多一个 `JSCo *co` 参数。`JS_CallInternal` 变成以
  `co = NULL` 调用它的薄封装，普通调用不可挂起。
- 解释器内新增协程路径：
  - 入口处从堆帧恢复执行。
  - `OP_call` / `OP_tail_call`、`OP_call_method` / `OP_tail_call_method`、`OP_apply`（非构造调用）、
    `OP_for_of_next`（仅用户自定义的 `next`）在协程内改走 `js_co_start_call`，可在此挂起。
  - 新增出口标签 `co_finish_call`、`co_transfer`、`co_complete`；协程内的异常与正常返回都经
    `co_complete` 离开。
- `JS_FreeRuntime` 开头调用 `js_co_free_runtime`。
- 新增 `#include <stdatomic.h>`。

## 2. 宿主观测接口

- `JS_SetErrorCallback`：进程级回调。生成错误回溯时（`build_backtrace`）把错误消息和调用栈
  交给宿主，不改变待处理的异常。
- `JS_GetAutoGCStats`：自动 GC 的次数与累计耗时，在 `js_trigger_gc` 中统计。
  `JSRuntime` 新增字段 `auto_gc_stats`。

## 3. 指令融合

解释器把下面三种相邻指令序列当作一步执行。不新增、不改写字节码。

- `get_loc0..3` / `get_loc8` / `get_loc_check` + `get_field`：读局部变量所持对象的自有数据属性。
- `lt` / `lte` / `gt` / `gte` / `eq` / `neq` / `strict_eq` / `strict_neq` + `if_false8`：
  两个 int32 比较后直接跳转。
- `get_loc_check i` + `post_inc` + `put_loc_check i` + `drop`：结果被丢弃的 int32 局部变量自增。

实现都在 `quickjs.c`：辅助函数 `arc_fusion_live`、`arc_own_data_field`，宏 `ARC_PUSH_LOCAL`、
`ARC_BRANCH_ON_INT_CMP`，以及上述指令处理处的调用。检查不通过时退回原指令。
开启 `JS_DUMP_BYTECODE_STEP` 单步跟踪时融合自动停用。

## 4. 与官方不同的接口签名

- `JSInterruptHandler` 保持 `int (JSRuntime *rt, void *opaque)`。官方在 `876442b` 把第一个参数
  改成了 `JSContext *ctx`，本仓库撤销了该提交。涉及 `quickjs.h`、`quickjs.c`（两处调用）、
  `quickjs-libc.c`、`api-test.c`、`run-test262.c`。

## 5. 健壮性修复

- `js_bound_function_finalizer`、`js_bound_function_mark`：负载指针为空时直接返回。
- `JS_AutoInitProperty`：初始化函数失败时保留惰性属性，下次访问可重试。
- `js_function_bind`：检查定义 `length`、`name` 属性的返回值，失败则抛出。
- `JS_ReadObjectAtoms`、`bc_reader_free`：原子表下标改为 `uint32_t`。

## 6. 其他文件

- `test262` 子模块指向 `a5e69a1`，官方 v0.18.0 指向 `5ef1e57`。
- `tests/test_cyclic_import.js`：官方 v0.18.0 没有此文件，本仓库保留。
- `README_EXTENSIONS.md`、`STACKFUL_MAGIC.md`、`STACKFUL_README.md`、`TINA_MIGRATION_PLAN.md`、
  `YIELD_RESUME_DATA.md`：本仓库自带的历史文档，描述的是已退役的旧协程方案，不对应现有代码。
