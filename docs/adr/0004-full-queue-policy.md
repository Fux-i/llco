# 队列满时对外返回失败，resume_on 回退为内联继续

本地队列与 scheduler 共享队列都以 `QUEUE_CAPACITY = 8192` 为容量。`scheduler::submit` 从轮转起点尝试 idle handoff；没有 engine 接收时只进入共享队列，满则销毁帧并返回 false，不再回退到 busy engine 的本地队列（[ADR-0015](0015-idle-handoff-and-shared-queue.md)）。`engine::try_add` 满时返回 false 并保留调用方所有权；`spawn` / `submit_at` 满时销毁已移交的帧并返回 false。

协程内部的恢复路径保留内联回退：`resume_on` 入队失败就在当前线程继续，event 恢复入队失败也在 `set()` 调用线程内联执行。因此这两条路径不保证成功切换到目标线程；ring 绑定对象的线程约束仍需由调用方遵守。

## Considered Options

- engine 满载即 `terminate`：把容量问题升级成进程死亡。
- 阻塞 push：atomic_queue 的阻塞 `push` 是纯自旋，没有超时、取消或 closed 状态，目标消费者等待源 engine 时可能死锁。
- 无界 fallback 队列：失去有界积压与拒绝语义。
- 共享队列满后继续投递 busy engine：任务会重新堆在已忙的线程后面，且接纳上限混入各本地队列剩余容量，违背 ADR-0015 的放置规则。
- `queue_full_policy = reject | block | terminate` 配置位：当前不提供阻塞策略，也不增加策略接口。

## Consequences

- `try_add` / `spawn` / `submit` / `submit_at` 的返回值必须检查；`run` 家族把提交失败转成 `std::runtime_error`，已接收的任务不回滚。
- `engine::try_adopt` 接受已 `release()` 的帧，失败不销毁；它继续用于本地所有权移交，普通 `submit` 已不再用它沿环试投 busy engine。
- 满载测试按 `QUEUE_CAPACITY` 写容量相对断言。本地队列空位不代表 `submit` 必须成功，共享队列积压也不代表所有 engine 都在执行用户代码。
- idle handoff 成功 claim 后即使本地入队失败也要 signal；失败句柄仍由提交方持有，可以继续扫描或尝试共享队列。
- detached 任务的 handler 归属由提交入口决定：`submit` 使用 scheduler handler，`submit_at` / `spawn` 使用 engine handler；拥有 handler 的对象须覆盖任务生命期。
