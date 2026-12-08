# scheduler 是进程内单例

> 修订（ADR-0012）：公开面另有 `submit_at(index, task)`，配合自由函数 `run_at` / `sync_run_at` 把放置钉在一个 engine 上。
>
> 修订（[ADR-0015](0015-idle-handoff-and-shared-queue.md)）：新增共享队列积压采样 `pending()` 与 `set_exception_handler(...)`；`submit` 统一使用 scheduler handler，`submit_at` / `spawn` 仍用 engine handler。只有没有其管理的任务存活时才能修改 scheduler handler，`init` 恢复 default，`stop` 保留设置。

推翻 [ADR-0002](0002-scheduler-is-an-instance.md)。scheduler 不再由使用者构造，而是进程内唯一的懒构造单例，公开面全是静态函数：`init(n)` / `submit` / `stop` / `size` / `engine_at`，外加两个自由函数入口 `llco::run(...)` / `llco::sync_run(...)`。

理由只有一条：**"提交"需要一个固定的落点，而把它当参数传下去，会把调度拓扑写进每个协程的签名。** M13 之后，`echo` / `accept_loop` / `stop_accept` / `parent` 全都带一个 `scheduler *s`，只为了 `s->submit` 和 `s->engine_at(0)`。

ADR-0002 当初拒绝单例的理由是"测试需要同时存在两个互不干扰的 scheduler"。复核后发现不成立：全仓库没有一个用例要求两套池子**同时**存活，需要的是**先后隔离**——每个用例要一个干净的池子、并且能指定 engine 数。`init(n)` 重建池子正好提供这一点。

## 1. 形态

- `scheduler::instance()` 是私有 Meyers 静态，**建池与实例化分离**：构造不启动任何 engine，`init(n)` 建 `n` 个；没写 `init()` 时由第一次 `submit` / `size()` / `engine_at()` 按 `hardware_concurrency()` 兜底（`std::call_once`，并发首次提交也只建一次池），所以不写 `init()` 也能直接 `submit`。
- `init(n)` 幂等重建：先 `stop()` 旧池，再建 `n` 个 engine（`n == 0` 夹到 1）。**同一个 n 也重建**——这是测试的归零点，不能省。
- `stop()` 先向全部 engine 请求停止，再逐个等待本地/共享队列为空及各自 I/O 归零；不保证任意 event 悬挂任务完成，但**保留 engine 对象**：`loop_count()`、`wakeup_count()`、`ring().running_io()` 在 stop 之后仍然可读（demo 打印统计、测试断言关停都依赖它）。之后 `submit` 返回 `false`，要靠 `init(n)` 恢复。
- 析构调用 `stop()`；应用仍须先完成必要的任务同步与 I/O 取消，避免残留悬挂任务或无限等待。

## 2. 入口：run / sync_run

```cpp
llco::run(server());                                  // submit 后立即返回
llco::run([]() -> task<> { /* ... */ });              // 就地写协程
llco::sync_run(task_a(), task_b());                   // 提交并阻塞到全部完成
llco::run(std::move(batch));                          // 容器里的任务，右值 range
```

- 两个入口都接受任意 `task<T>` 并**丢弃返回值**：没有结果通道，也没有异常通道——任务抛异常走 scheduler 的 handler（默认终止），和 detached 任务一致。
- `sync_run` 的等待单位是"这批任务全部结束"，不看子任务；提交被拒时同样抛 `std::runtime_error`。
- 容器重载只收右值 range（`run(std::move(batch))`），`sync_run` 另要求 `sized_range`（提交前要定批次计数）；元素类型必须是 `task<T>`，用 `TaskBatch` / `SizedTaskBatch` concept 约束。
- callable 重载用 `TaskMaker` concept（`concepts/task_maker.hpp`）约束：可调用且返回 `Task`，否则在重载决议阶段就报错，而不是掉进函数体。
- 协程 lambda **必须写返回类型**：`co_return` 不能出现在返回类型推导的函数里（clang 22 实测 `error: 'co_return' cannot be used in a function with a deduced return type`）。没有宏包装，这是语言的约束。
- 闭包由 `detail::invoked` 搬进协程帧再调用：lambda 协程把闭包当 `this`，若在调用点就地析构，帧里访问捕获就是悬空（ASan 实测 `stack-use-after-scope`）。

## Considered Options

- **保持普通实例，另加可选访问点**（ADR-0002 留的口子）：类仍可构造，`instance()` 只是便利。放弃是因为收益只有一半——参数还是得传。
- **scoped `run(engines, task)`（RAII，无全局）**：不引入全局状态，但"进程只有一套池子"的意图没被表达；而且 run 之外提交的任务（accept loop 交给连接）仍然拿不到 scheduler。
- **纯析构、不可重建**：省掉 `init`，但 engine 数在进程内固定，现有 7 个要求 1/2/4 个 engine 的用例里 6 个没法共存。
- **可重建单例 + 全静态面**（本 ADR）：代价是多一个进程级状态和一条 `init` 约定，换来调用点不再携带调度器。

## Consequences

- 进程内不能有两套 runtime；需要两个独立 reactor 的场景（多实例嵌入、并行跑两种拓扑）不再支持。
- `init` / `stop` 不能与 `submit` 并发：它们替换的是 engine 表本身，这一条只写进注释，不加锁。
- `sync_run` 阻塞调用线程，只能从非 engine 线程调用（与 `sync_wait` 同一条约束）；从任务里调用会占住一条 engine 线程等待别的 engine。
- 测试的固定写法：每个用例第一行 `scheduler::init(N)`；`stop()` 之后 `engine_at(i)` 仍然有效，但任何 `submit` 都会被拒绝。
- `engine` 不再是"给用户手动用的对象"之外的东西：它仍然可构造（manual engine），单例只包 scheduler。
- `llco.hpp` 多了 `runtime/run.decl.hpp`；`scheduler` 的成员 `run` 删除，由 `llco::run` 取代。