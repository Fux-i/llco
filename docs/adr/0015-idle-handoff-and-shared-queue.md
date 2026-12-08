# 未启动任务优先交给 idle engine，其余进入有界共享队列

原来的轮转放置会把新任务排在 busy engine 的本地队列中，即使其它 engine 随后空闲也无法领取。现在 `scheduler::submit` 从轮转游标选出的起点扫描 `engine::try_add_if_idle`，未被接收的任务进入 scheduler 持有的有界 `queue<handle>`；已启动任务不自动迁移。这替代 [ADR-0005](0005-placement-is-round-robin.md) 的放置规则，并修订 [ADR-0004](0004-full-queue-policy.md) 的满载路径。

## 提交与消费

- `try_add_if_idle` 先 claim idle，再尝试本地入队；claim 成功后无条件 `signal()`，包括本地入队失败的情况。失败不销毁句柄，提交方继续扫描。
- 一圈没有 engine 接收时尝试共享队列，容量为 `QUEUE_CAPACITY = 8192`。共享入队成功后尝试唤醒一个 idle engine；共享队列满则销毁帧并返回 false，禁止再投 busy engine 的本地队列。scheduler 已停止时也销毁帧并返回 false。
- `engine::start(cpu, shared = nullptr)` 可选注入队列源；engine 不认识 scheduler，源须比使用它的 engine 活得更久。每轮依次 drain 本地队列、从共享队列最多取一个任务并 resume、submit SQ、reap CQ，再检查退出或进入 idle。
- manual `run_once()` / `drain()` 仍只消费本地队列。`submit_at` / `spawn` 也仍走指定 engine 的本地队列，不走共享队列。

## 唤醒与关停

普通本地/共享发布与入睡使用双侧 `seq_cst` fence：生产者 publish → fence → idle check/exchange；消费者 `idle = true` → fence → 复查本地队列、共享队列、CQ、SQ、stop。只有这些工作源都空、且没有 stop 时才阻塞。源码顺序或单侧 fence 不足以排除双方都未观察到对方发布的情况。idle handoff 已 claim 掉 idle，必须直接 signal，不能再依赖会跳过通知的 idle 检查。

scheduler 先对全部 engine `request_stop()`，再逐个 `stop()`。每个 loop 仅在本地队列与共享队列都空、自己的 `running_io() == 0` 时退出；I/O 必须在提交线程退出前处理完。该条件不等待其它 engine 的 in-flight 任务，也不保证任意 event 悬挂任务完成。生命周期操作 `init` / `stop` 不与外部提交并发的既有约定保留，应用须先完成必要的任务同步；自我续期的 I/O 仍可让关停无界。

## 所有权、异常与观测

`submit` 在交出句柄前绑定 scheduler exception handler，idle 直投和共享领取使用同一个 handler；`submit_at` / `spawn` 保留 engine handler。新增 `scheduler::set_exception_handler`，只能在没有其管理的任务存活时修改，且 handler 不得抛异常。setter 会先初始化从未启动过的默认池，再设置 handler；首次直接调用 setter 后再 `submit` 不会因隐式初始化丢失该设置。显式 `init` 在结束旧池后仍恢复 default handler，`stop` 保留设置；默认仍调用 `std::terminate`。

需要指定池大小时，在显式初始化之后、提交任务之前设置 handler；后续每次显式 `init` 后都需要重新设置：

```cpp
scheduler::init(4);
scheduler::set_exception_handler(my_handler); // my_handler must not throw
```

`scheduler::pending()` 不隐式启动池，只采样共享队列中尚未领取的句柄数，不包含本地队列、in-flight / 悬挂任务或 I/O；`engine::load()` 仍只采样本地队列。两者为零不等于所有任务完成，也不能证明可以修改 handler。

## Considered Options

- 保留轮转并向 busy engine 投递：任务可能滞留在该 engine 的本地队列，后续空闲的 engine 无法接手。
- 按队列长度选最短：长度采样不包含正在执行或悬挂的工作，无法表示实际负载。
- 自动迁移已启动任务或 work stealing：ring 及其关联对象有线程约束，本次只改变未启动任务的首次执行位置。
- 无界共享队列：无法保留明确的容量和拒绝语义。

## Consequences

- idle handoff 是最佳努力；idle 标记表示循环准备睡眠，可能仍有未完成 I/O，且观察与提交之间状态会变化。轮转只决定扫描起点，不保证严格 RR、TCP 连接均分或吞吐提升。
- 每轮最多一个共享任务限制了该阶段的工作量，但不保证不饿死：本地 drain 可以被持续补充，CQ reap 也可持续执行，用户代码还可能阻塞线程。
- 连接在目标 engine 首次执行后构造 `net::connection` 并绑定 ring，此后不能随意跨线程。未启动任务也可能捕获 ring 相关对象，此类任务必须用 `submit_at` / `run_at` 提交到所属 engine。
- 已有 `resume_on` 和 event 满载内联回退保留；event 在目标本地队列满时可能在 `set()` 调用线程执行用户代码。上述放置规则没有提供任意恢复路径的跨线程亲和保证。
- 本地队列仍有空位时，`submit` 也可能因共享队列满而拒绝。这是有界共享积压的预期语义；[新旧调度 A/B 实测](../bench-scheduler.md)记录了异构任务的收益、空任务的开销，以及共享队列满时的接收数。
