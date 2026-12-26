# llco 架构

## 一句话

llco 是一个 C++23 协程编排框架：**task** 负责"怎么写"，**engine** 负责"在哪条线程上按什么顺序跑"，**scheduler** 负责"该放到哪个 engine"。三者之间只通过协程句柄和队列耦合。

## 目标与边界

**目标**

- **易懂**：每一层都能单独读懂，engine 的核心循环不超过一屏，每个模块只有一个职责。
- **易用**：写业务的人只写 `task<T>` 和 `co_await`，不需要知道队列、线程、唤醒的存在。
- **执行开销**：`co_await` 子任务直接传递控制权；队列是无锁 MPMC。跨线程投递可能写 eventfd，idle handoff 成功 claim 后无条件发送通知，性能需要按实际负载测量。
- **可替换**：队列、IO 后端都能换实现，且换实现不触碰上层；放置规则直接写在 scheduler 里（[ADR-0015](adr/0015-idle-handoff-and-shared-queue.md)）。

**非目标（明确不做）**

- 不用在热路径上：协程不是低延迟路径的方案，llco 面向 off-hot-path 的任务编排。
- 不追求 P2300 / `std::execution` 兼容：本机 libc++ 尚未实现 senders/receivers，调度层手写。
- 不做抢占式调度、不做跨进程、不做并行算法的包装。

## 分层与依赖方向

```mermaid
flowchart TB
  U["用户代码<br/>task&lt;T&gt; + co_await"] -->|"run / run_at / sync_run / submit / sync_wait"| S["scheduler 单例<br/>N 个 engine + 共享队列"]
  S -->|"try_add_if_idle(handle)"| E["engine（单线程执行上下文）"]
  S -->|"未被 idle engine 接收"| SQ["有界共享队列"]
  SQ -->|"每轮最多一个"| E
  E --> Q["本地队列<br/>atomic_queue2 适配层"]
  E --> R["io_uring<br/>每 engine 一个，仅本线程使用"]
  R --> F["eventfd<br/>完成通知 + 跨线程唤醒（共用一个）"]
  E --> T["trace<br/>Chrome Trace JSON，默认关闭"]
```

**依赖方向是单向的**，这条规则决定模块怎么切：

- `engine` 认识 queue、io_uring、trace 和 `task`（只为 `spawn`），**不认识** scheduler。`start(cpu, shared = nullptr)` 可选注入一个共享 `queue<handle>` 源，该源须比 engine 活得更久；不传时仍可独立使用。
- `scheduler` 认识 engine，并在提交时把 detached 任务的异常处理绑定到相应 handler。
- `sync`（event / latch）认识 engine：挂起时记下 `current_engine()`，唤醒时 `try_add` 回那个 engine；队列满仍回退内联，不认识 scheduler。
- `task` 不认识 engine；唯一需要 engine 的地方是 `co_await resume_on(e)`，它只依赖一个最小概念（见下），不依赖 engine 类型。
- `io_uring` 只在 engine 内部使用，不泄漏到 task 层。

## 关键概念

- **`Executor` 概念**：`resume_on` 唯一依赖的东西；engine、manual engine 都满足它。要求返回值**恰好**是 `bool`，不接受可隐式转换的 `int`：

```cpp
template <class E>
concept Executor = requires(E& e, std::coroutine_handle<> h) {
    { e.try_add(h) } -> std::same_as<bool>;
};
```

概念名用 CamelCase（`.clang-tidy` 的 `ConceptCase`），刻意和 lower_case 的具体类区分开。
- **handle 是唯一的交换单位**：队列里只放 `std::coroutine_handle<>`（8 字节、可平凡拷贝）。awaiter 不放队列——它活在协程帧里，寿命与队列不一致。
- **父协程**：一个协程结束后把控制权交回去的那个协程，也就是 `co_await` 它的那个协程。顶层任务没有父协程，控制权交回 `noop_coroutine`。
- **`sync_wait` 是调用线程的阻塞点**：`promise_base` 存一个 `std::binary_semaphore *`，`final_awaiter::await_suspend` 里**先** `release()` 再处理 continuation / detached（否则帧可能先被销毁）；`sync_wait` 在调用线程上 `resume()` 启动 root，然后阻塞在 semaphore 上，所以任务中途 `resume_on` 到别的 engine 也能被正确唤醒。这与 engine 自己的 eventfd 阻塞点无关。
- **scheduler 是进程内单例**（ADR-0010，推翻 ADR-0002）：`scheduler::init(n)` 建（或重建）N 个 engine；没 init 时由第一次 `submit` / `size()` / `engine_at()` 按 `hardware_concurrency()` 兜底建池，构造本身不启动线程。`submit` 从轮转起点扫描 idle engine，未被接收的任务进入有界共享队列（[ADR-0015](adr/0015-idle-handoff-and-shared-queue.md)）。`engine_at(i)` 是测试与 demo 的入口。
- **trace 是环境级的**：`llco::trace` 是命名空间而非对象（不做单例）；`trace::scope` 构造发 `B`、析构发 `E`，RAII 保证配对，只适合严格嵌套、不跨挂起的切片；跨挂起的长寿区间（连接生命期）用 `trace::async_scope`，发 Chrome 的 async `b`/`e` 对（`cat`+`id` 匹配），不受嵌套约束。每线程一条线程轨道（`thread_local` 缓冲 + 全局注册表，线程退出时搬进 `finished`），`trace::flush(path)` 写出 Chromium JSON 并排空。引擎埋点受 `LLCO_TRACE` 编译期开关控制，默认 0 时 `run_once()` 一行都不多。

## 一次任务的生命周期

1. 用户写 `task<T>`（惰性，未开始）。`main` 通过 `scheduler::submit(std::move(t))`、`llco::run(...)`、`llco::run_at(i, ...)`（钉在 engine i 上，ADR-0012）或 `engine.spawn(std::move(t))` 交出所有权；或者在自己的协程里 `co_await` 一个子任务。
2. 提交：`task::release()` 交出句柄 → `submit` 尝试 idle handoff，否则进入共享队列并尝试唤醒一个 idle engine；`submit_at` / `spawn` 进入指定 engine 的本地队列。
3. engine 线程取出句柄 → `resume()` → 协程跑到第一个真正的挂起点。
4. 协程里 `co_await` 子任务：**inline symmetric transfer**，同一个线程直接跑子协程，不入队（ADR-0001）。
5. 需要换 engine / 换线程时：`co_await resume_on(other_engine)` → 自己的句柄入队（队列满则内联继续，ADR-0004）。
6. 协程结束：final awaiter 把控制权交回**父协程**；如果是 detached 任务，则就地自毁。
7. `sync_wait(t)` 的调用线程（很可能是 `main`）用 `std::binary_semaphore` 阻塞到任务结束，再把值或异常取走。**注意**：这是调用线程的阻塞点，与 engine 的 blocking point 无关，两者不共用原语。

## 五条关键机制

### 1. 父协程在哪条线程上继续：默认 inline

`co_await` 子任务时不经过队列（ADR-0001）。代价是一条链会占用栈深度、且不会主动换线程；收益是默认路径没有任何队列往返。需要公平性或防线长栈时补 `yield_on(engine)`，而不是改默认行为。

### 2. 阻塞点：每 engine 一个 ring + 一个共享 eventfd

每个 engine 建一个 io_uring 实例（只建一次、跨 `start`/`stop` 复用、只由本线程使用），用普通 `io_uring_register_eventfd` 把该 engine 的 eventfd 绑进 ring，完成通知和跨线程唤醒共用 `read(eventfd)` 这一个阻塞点（ADR-0003）。每轮顺序是 **drain 本地队列 → 从共享队列最多取一个任务并 resume → submit SQ → reap CQ → 判断退出或 idle**。阻塞前须确认本地/共享队列与 CQ 都空、SQ 无未提交项且未收到 stop。manual engine 的 `run_once()` / `drain()` 只消费本地队列，不领取共享任务。一个 ring 只接受一个注册，所以 `stop()` 先 unregister 再 close fd（ADR-0006）。

普通入队通知用 idle 状态合并唤醒。生产者先发布任务，执行 `seq_cst` fence，再检查/交换 idle；消费者先置 `idle = true`，执行 `seq_cst` fence，再复查本地/共享队列、CQ、SQ 和 stop。这两侧的 fence 防止双方都漏看对方的发布，不能只靠“先置 idle 再复查”的源码顺序。idle handoff 则先 claim idle，再尝试本地入队，并**无条件 `signal()`**：包括 claim 成功但本地入队失败的情况，因为 claim 已经清掉 idle，不能再依赖普通通知的 idle 检查。内核 completion 直接写 fd，可能造成额外通知；idle 表示循环准备睡眠，不表示没有 in-flight I/O。

### 3. 满载与背压

本地队列与共享队列都使用 `QUEUE_CAPACITY = 8192`。`submit` 扫描一圈仍未被 idle engine 接收时只尝试共享队列；共享队列满则销毁帧并返回 false，**不再向 busy engine 的本地队列回退**。`spawn` / `submit_at` 本地队列满时也销毁帧并返回 false。`resume_on` 与 event 恢复的本地入队失败时保留现有内联回退（ADR-0004）。不阻塞，也不引入无界后备。

### 4. 所有权与异常

- `task` 拥有帧，析构即 `destroy()`；`release()` 显式交出句柄。
- `spawn` 之后所有权归 engine：帧在 `final_suspend` 处自毁（promise 的 detached 位）；engine 必须比它 spawn 出去的任务存活更久，manual engine 销毁前先排空队列。
- 未捕获异常存在 promise 里，由 `co_await` 处 rethrow。经 `submit` 交出的 detached 任务统一使用 scheduler 的 exception handler，idle 直投与共享领取一致；`submit_at` / `spawn` 仍使用目标 engine 的 handler。默认 handler 调用 `std::terminate`。
- `scheduler::set_exception_handler(...)` 只能在没有其管理的任务存活时更改，handler 不得抛异常；`pending() == 0` 不能证明此条件。setter 会先初始化从未启动过的默认池，再设置 handler，因此首次直接调用 setter 后再 `submit` 会保留该设置。显式 `init` 排空旧池后仍重置为 default，`stop` 保留设置；采用显式初始化时按 `init` → 设置 handler → 提交任务调用（[示例](adr/0015-idle-handoff-and-shared-queue.md)）。

### 5. 关停顺序

`scheduler::stop()` 先对全部 engine 调用 `request_stop()`，再逐个调用 `stop()` / join。每个循环只有在 **本地队列为空、共享队列为空、自己的 `running_io() == 0`** 时才退出。随后调用线程继续处理该 engine 的本地残留和其 I/O，最后 unregister eventfd 并 close fd。

- 循环自己的退出条件里带 `running_io() == 0`：**内核把 op 记在提交它的线程上**，提交线程一退出，还没完成的 op 就会以 `-ECANCELED` 回来（实测 `res=-125`；由仍然存活的线程提交则正常 `res=1`）。所以关停期间的排空必须在循环线程上完成，不能留给 join 之后的调用线程。
- join 后的本地 drain 保留用于处理循环退出检查之后到达的残留；它不领取共享任务，也不改变生命周期操作不得与外部 `submit` 并发的约定。

析构调用 `stop()`。这些条件不等同于“所有协程完成”：任意悬挂在 event 上、没有排队也没有 I/O 的任务不在等待条件内；一个 engine 也不等待其它 engine 的 in-flight 任务。应用须在关停前完成必要的同步和资源回收。自我续期的 I/O 可能让停机无界，未完成的 recv 需要先 cancel，timer 会等到到期。

## scheduler：idle handoff 与有界共享队列

- `scheduler::submit(task<T>&&)`：`release()` 并绑定 scheduler handler → 从 `m_next.fetch_add(1) % n` 起扫描一圈 `try_add_if_idle` → 接收则返回 true；否则放入共享队列并尝试唤醒一个 idle engine。共享队列满或 scheduler 已停止时销毁帧并返回 false（ADR-0015）。轮转只决定扫描起点，idle claim 是最佳努力，不保证严格 RR 或连接均分。
- `scheduler::submit_at(index, task<T>&&)`：只进入指定 engine 的本地队列，使用该 engine 的异常 handler；不尝试 idle 扫描或共享队列。`llco::run_at` / `sync_run_at` 是其便利入口，提交失败时抛 `std::runtime_error`（ADR-0012）。
- `llco::run(tasks...)` 是便利入口：任意多个 `task<T>` 一次提交，第一个装不下就抛 `std::runtime_error`（已接受的任务继续跑；被拒的帧按 ADR-0004 销毁，不回滚）。`sync_run(tasks...)` 提交后阻塞到这批任务全部结束，返回值与异常都不收集。
- 单例与重建：`init(n)` 每次都换一套 engine（同 n 也重建），这是测试之间的归零点；`stop()` 保留 engine 对象，所以 `loop_count()` / `running_io()` 在关停后仍可读（ADR-0010）。
- 共享队列只放未启动任务。已经开始执行的任务不会自动迁移；显式 `resume_on` 与现有 awaiter 的恢复规则保持不变。即使任务尚未启动，只要捕获了 ring 相关对象，也必须用 `submit_at` / `run_at` 固定到所属 engine。
- `engine::load()` 采样本地队列长度，`scheduler::pending()` 采样共享队列积压且不隐式启动池；两者都不表示 in-flight 任务或 I/O 数量，也不用于判断所有任务完成。
- 每轮最多取一个共享任务，让完成一轮本地 drain 后有机会继续提交和 reap I/O；它不提供不饿死保证。本地 drain 可以因持续补充而不返回，一次 CQ 快照内的回调也可能耗时很长，阻塞的用户代码同样占住执行线程。
- 跨 engine 继续执行仍走 M3 的 `resume_on`：目标 engine 只是另一个满足 `Executor` 的对象。trace 里每个 engine 线程把自己的线程轨道命名为 `engine-i`，继续执行表现为同一条 `resume` 切片出现在另一条线程轨道上；不做 flow 箭头，因为 `resume_on` 的 `await_suspend` 只拿到类型擦除的句柄，够不到 promise。
- 线程轨道命名整段包在 `#if LLCO_TRACE` 里：默认构建没有 `m_lane` 成员、没有 `set_lane`、循环里也没有那一行。

## 同步原语与组合写法

- **`event<T>` 是唯一的基元**：一次性、广播。`set` 之前 `wait` 挂起；`set` 之后所有等待者恢复，各自拿到一份值的拷贝。等待者是侵入式 `next` 栈上的节点，活在协程帧里，不额外分配。
- **`latch` = 计数 + `event<void>`**：`count_down()` 归零时 `set()` 一次。
- **唤醒后的恢复位置**：awaiter 在挂起时记下 `current_engine()`；`set()` 先尝试 `try_add` 回那个 engine，同 engine 也先入队。没有归属的协程（`sync_wait` 的 root、manual engine）或队列满时内联恢复。因此 `set()` 在回退路径可以执行用户代码，不能据此保证所有恢复都留在原线程；ring 相关对象仍要求在所属线程使用。
- **`when_all` / `when_any` 不是组件，是组合写法**：

```cpp
// when_all：latch 计数
latch done{n};
for (std::size_t i = 0; i < n; ++i)
    scheduler::submit(work(i, &out[i], &done));   // 子任务最后一行 done.count_down()
co_await done.wait();

// when_any：event 必须共享，未完成任务还会引用它
auto first = std::make_shared<event<int>>();
for (std::size_t i = 0; i < n; ++i)
    scheduler::submit(probe(i, first));           // 子任务结束前 first->set(i)
const int winner = co_await first->wait();
```

不做组合器的理由：`when_all` 只是 latch 的三行样板，factory 形态还会限制"子任务由别人提交"的场景；`when_any` 的难点是共享状态寿命，做成组件反而掩盖了"剩余任务还在跑"的事实。等以后有取消机制，`when_any` 才有"取消未完成任务"的实质工作，那时再考虑组件化。

## 网络层

### M12：TCP 连接

一条连接 = 一个 detached 协程：`accept` 拿到 fd → `recv`/`send` 循环 → 读回 0（EOF）或异常 → `shutdown(SHUT_WR)` → `close`。`accept_loop` 自己也是协程，每接一个连接就提交一个回显任务。调用点用的是两个轻量封装（`net::connection` / `net::listener`），`io::` 层仍然只认显式 `ring&`。

- **数据面只走 `send`/`recv`**：`IORING_OP_WRITE` 在 peer 已关闭时 `res=-32` 且**真的投递 SIGPIPE**（SIG_DFL 下杀进程），`IORING_OP_SEND` 不会；`io::send` 硬编码 `MSG_NOSIGNAL`，不赌内核版本。`read`/`write` 只给 pipe 与文件（ADR-0007）。
- **提交时机**：`accept`/`connect`/`cancel`/`timeout` 与读写共用同一条路径——awaiter 只填 SQE，循环统一 `submit`；`connect` 的 `sockaddr_in` 被内核在提交时拷走，所以地址只需活到协程挂起期间。
- **关停**：`stop()` 要等 `running_io() == 0`，而监听 fd 上的 pending accept 永远等不到——`io::cancel(ring, fd)` 把它打断成 `-ECANCELED`；cancel 取消该 fd 上全部未完成 op，自己返回取消掉的个数，没有可取消的 op 时返回 `0`（映射成 `false`，不是异常）。demo 的收尾是：信号 → `sync_run_at(0, ...)` 调 cancel → `stop()` → `close(listener)`。
- **fd 契约**：listener 与 accepted fd 都是非阻塞 + close-on-exec；关掉之前该 fd 上不能有未完成 op。IPv4 only（`connect` 收 `sockaddr_in`）。
- **错误语义**：内核返回值可能是负数的稳态操作（read/write/recv/send/accept/connect/cancel/timeout）一律返回 `std::expected<T, std::error_code>`，不抛；只有启动期与不变量失败才抛，未捕获即终止（ADR-0009）。
- **两个轻量封装**：`net::connection{fd}` / `net::listener{port}` 把当前 engine 的 ring 和 fd 收进对象，`{ring, fd}` / `{ring, port}` 留给 manual engine、caller 线程与非默认归属（ADR-0012）——成员函数直接返回 awaiter（`conn.recv(buf)`、`conn.send(view)`），`listener.accept()` 的 `await_resume` 是 `expected<connection, error_code>`，`listener.cancel()` 就是收尾那一发取消。fd 由析构关闭，`connection` 可 move（源置 -1），所以"把连接 move 进 `spawn` 的帧、帧被销毁时关 fd"是自动的。

### M13：连接由 scheduler 放置

一个 listener 在 engine 0 上，acceptor 用 `listener.accept_fd()` 拿原始 fd，将 `serve(fd)` 交给 `scheduler::submit` 的 idle handoff / 共享队列；`serve` 在目标 engine 上首次执行后才构造 `net::connection{fd}`，绑定当前 engine 的 ring。连接已绑定 ring 后不能随意跨线程，scheduler 不自动迁移它。listener 的归属与 acceptor 的放置用 `net::listener{port}` + `run_at(0, ...)` / `sync_run_at(0, ...)` 表达（ADR-0012）。不使用 `SO_REUSEPORT`，也不保证 TCP 连接均分（ADR-0008 / ADR-0015）。

代价与边界：acceptor 单线程且与 engine 0 共用线程；任务可能在同一 engine 或其它 engine 首次执行，入队与唤醒开销取决于实际路径。共享队列满时按 ADR-0004 拒绝提交，调用方仍须处理原始 fd 的所有权。关停取消 listener 后，仍有未完成 recv 的连接会让 `stop()` 等待；只悬挂在 event 上的任务则不保证等完。trace 里的 accept 与 echo 可能位于同一条轨道。

### TCP multishot accept

`co_await listener.accept_multishot(callback)` 提交一个持续请求，返回 `std::expected<void, std::error_code>`。回调按值保存在 awaiter 中，可只移动，须能以 `int` 参数无异常调用。每个成功的 fd 带 `SOCK_NONBLOCK | SOCK_CLOEXEC`，所有权交给回调。回调在 listener 的 ring 属主线程同步运行，应尽快返回。提交连接任务失败时由回调关闭 fd。

`ring::reap()` 先 peek，再记录就绪 CQE 数。每轮至多处理这个快照，后来到达的 CQE 留待下一轮，让 engine 有机会运行本地任务、共享任务和取消请求。达到上限时仍 peek 一次，让 liburing 有机会推进溢出队列。`completions()` 按实际消费的 CQE 计数，包含 raw；`running_io()` 计未结束的请求。

| 非空 `user_data` 的 CQE | 处理 |
|---|---|
| 带 `IORING_CQE_F_MORE` | 只分发中间结果；不减 `running_io`，不恢复协程 |
| 不带 `F_MORE` | 减一次 `running_io` 并恢复协程。multishot 的 `await_resume()` 交付最后一个有效 fd 或返回错误 |

所有可能产生 `F_MORE` 的已登记请求都必须继承 `multishot_completion`。`accept_multishot_awaiter<F>` 构造时将静态函数 `dispatch` 的指针交给基类。中间结果和最终成功的 fd 都通过它交给同一个回调。普通 `completion` 布局不变。raw 操作仍须清空 `user_data`。

库不自动重挂，也不回退到 oneshot。需要持续监听的调用者在成功终止后重新提交；关停时先在所属 engine 设置停止标志，再 `co_await listener.cancel()`，避免与最后一个成功结果竞争。取消请求和原请求各自完成，必须等原请求结束再销毁 listener。见[回显示例](../examples/multishot_echo_server.cpp)和[裸机对照](bench-accept.md)。

### UDP 数据报

[`net::udp_socket`](../include/llco/net/udp.decl.hpp) 默认使用当前 engine 的 ring，在 engine 外构造时显式传入 `io::ring &`。构造只创建 IPv4 socket；需要固定本地地址时调用 `bind`，端口填 0 由内核分配。创建和绑定失败抛出 `std::system_error`，异步操作通过 `std::expected` 返回错误。

- **固定对端**：`connect(peer)` 设置默认对端并限制接收来源，随后用 `send` 和 `recv`。与 TCP 共用的 `connect` 借用地址，调用方须保留地址直到操作完成。
- **逐包指定对端**：`send_to(buffer, peer)` 复制地址；`recv_from(buffer)` 返回 `io::datagram{size, peer}`，内容留在调用方的缓冲区。所有收发缓冲区都须保留到操作完成。
- **报文边界**：一次收发对应一条数据报，长度为 0 也有效。两种接收分别用 `recv` 和 `recvmsg`，均传入 `MSG_TRUNC` 获取原始长度。超过缓冲区时返回 `EMSGSIZE`，该报文已消费，下一次接收会读下一条。
- **关停**：在 ring 所属线程上调用 `cancel()`，并等所有操作完成再销毁 socket。[回显示例](../examples/udp_echo_server.cpp) 在取消前设置停止标志，避免收发恰好完成时再次挂起。

#### IPv4 组播（ASM）

收发共用 `udp_socket`。`net::ipv4` 接受网络字节序的 `in_addr` 和主机字节序的端口。以下代码在 engine 上运行，使用回环网卡；`inet_addr` 由 `<arpa/inet.h>` 提供。

```cpp
const in_addr group{.s_addr = inet_addr("239.255.0.1")};
const auto local = net::loopback(0).sin_addr;

net::udp_socket receiver;
receiver.reuse_address(true);
receiver.bind(net::ipv4({}, 9000));
receiver.join_group(group, local);

net::udp_socket sender;
sender.multicast_interface(local);
sender.multicast_ttl(1);
sender.multicast_loop(true);
if (co_await sender.send_to("hello", net::ipv4(group, 9000))) {
    std::array<char, 64> buffer{};
    if (auto packet = co_await receiver.recv_from(buffer))
        std::println("{} bytes", packet->size);
}
receiver.leave_group(group, local);
```

同端口的接收者都要在 `bind` 前开启 `reuse_address`。一个 socket 可加入多个组；加组和退组使用相同的网卡地址，省略时由内核选择。发送端无需加组，出口网卡、TTL 和本机回环单独配置。

配置方法同步执行，失败抛出 `std::system_error`。`join_group` 先关闭 Linux 的 `IP_MULTICAST_ALL`，使通配地址绑定的 socket 只接收自己订阅的组播流量。若随后加组失败，该选项仍保持关闭。退组不会清空已排队的报文，关闭 socket 时内核清理剩余订阅。

## 文件布局约定

`include/llco/` 按层分目录，纯 header-only（**没有 `src/`**，CMake 里 `llco` 是 INTERFACE 库）：

```
include/llco/
  llco.hpp                                # 聚合头文件：只列用户会直接写到的类型
  attr.hpp  config.hpp                    # 跨切面：每一层都 include，留在顶层
  concepts/ executor.hpp  task_maker.hpp  task_batch.hpp  # 只放 concept
  core/     task.hpp  resume_on.hpp       # 模板，单文件
  runtime/  queue.*  engine.*  scheduler.*  run.*
  sync/     event.hpp  latch.hpp  sync_wait.hpp   # 基元 + 阻塞点；组合写法写在文档里
  trace/    trace.*
  io/       ring.*  op.*                  # ring 分发完成；op 是可等待操作，依赖 ring
  net/      socket.*  udp.*               # TCP 与 UDP 封装，异步操作交给 io 层
```

五条规则：

1. **拆分阈值**：非模板的具体类/自由函数，合并后超过 **50 行**或超过 **3 个方法**才拆成 `*.decl.hpp` + `*.impl.hpp`（方法数 = 公开成员函数 + 具名自由函数，awaiter 的 `await_*` 各算一个）。**模板也可以拆**（`run.*` 就是这么拆的）：`decl.hpp` 末尾收口 `impl.hpp`，两个文件都是头文件、实例化时全部可见，所以"拆开只会在实例化时才暴露问题"对 header-only 不成立。永远单文件的只有 `concepts/`、`attr`/`config`。已拆的模块不会因为以后变小而自动合并：阈值只在新增模块或大改时判一次。
2. **入口只有一个**：拆开的模块由 `*.decl.hpp` 末尾 `#include <llco/.../同模块.impl.hpp>` 收口；`*.impl.hpp` 顶部反过来 include `.decl.hpp`（`#pragma once` 兜住循环）。用户永远只 include `.decl.hpp`，不存在"忘了 include impl 导致链接错误"。同一模块拆成两个头时只许单向：`io/ring.*` 不得 include `io/op.*`。
3. **非模板函数必须 `inline`**：写在类外的成员函数/自由函数都要 `inline`（类内定义不用）。engine、scheduler、trace 都是具体类（engine 不按队列参数化，只认 `queue_type`），所以 `*.impl.hpp` 里每个定义都要自己加 `inline`。
4. **include 一律全路径**：内部头也写 `#include <llco/core/task.hpp>`，不用同目录相对写法。子目录里的相对写法会先在同一目录里找，M6/M7 就是这样撞上"找不到 attr.hpp"的。
5. **聚合头文件只列用户会直接写到的类型**：`task`、`resume_on`、`engine`、`scheduler`、`run`/`sync_run`、`sync_wait`。`attr`/`config`/`queue`/`concepts` 是内部依赖，trace/io 是可选重型模块，都不进聚合头文件；tests 保持精确 include，用来验证每个头文件自包含。

## 模块替换

| 模块 | 机制 | 换法 |
|---|---|---|
| queue | 别名 + 薄适配器 | 改 `runtime/queue.decl.hpp` 里的 `queue_backend`（容量常量在 `config.hpp`）；队列装什么元素由使用方自己写，engine 的成员类型在 `runtime/engine.decl.hpp` |
| 放置规则 | scheduler 内的 idle handoff + 共享队列（ADR-0015） | 尚无可替换策略接口 |
| IO | 只有一个实现（io_uring），具体类 + awaiter | 出现第二个后端时再抽接口；`io/ring.*` 管环与完成分发，`io/op.*` 是可等待操作，只许 op 依赖 ring |
| 网络 | `send`/`recv` + `accept`/`connect` + `cancel` + `timeout`，IPv4 only | 要 IPv6 / TLS 时再扩，不抽后端接口 |
| trace | 编译期开关 | `LLCO_TRACE=ON`（默认关，零开销） |

热路径（queue）用静态多态保证内联；目前没有非热虚接口，放置规则直接实现于 scheduler（ADR-0015）。CMake 只生成 `config.hpp`，不靠条件排除源码。

## 工程约束（本机实测，2026-10）

- **工具链**：clang 22.1.8 + libc++，`-std=c++23`，CMake 3.28.3 + Ninja，16 核。clang 22 不再需要 `-fcoroutines`（会报 unused 警告）。
- **五套构建由 `CMakePresets.json` 定义**，命令形态统一为 `cmake --preset <p> && cmake --build --preset <p> && ctest --preset <p>`：`default`（clang 22 + libc++，`build/`）、`asan`（`build/_asan`，ASan+UBSan，testPreset 里带 `ASAN_OPTIONS=detect_leaks=1`）、`tsan`（`build/_tsan`，ThreadSanitizer）、`trace`（`build/_trace`，`LLCO_TRACE=ON`）、`gcc`（g++-14，`build/_gcc`）。本地变体写进 `CMakeUserPresets.json`（已 gitignore）。
- **所有可执行文件输出到 `build/bin`**：`CMAKE_RUNTIME_OUTPUT_DIRECTORY` 全局设置，测试/示例/bench 共用同一个目录，脚本才能只靠 target 名定位二进制。
- **`<print>` 需要 GCC ≥ 14**：`default_exception_handler` 用 `std::println`。本机 GCC 13.3 的 libstdc++ 没有 `<print>`，clang 22 + libc++ 和 **GCC 14.2.0** 都能编（实测 g++-14 整个构建 16/16 通过）；直接运行 `cmake` 时默认挑到的 `g++` 是 13，这才是"不指定编译器就编译失败"的根因。
- **clang-tidy 必须与 clang 同主版本**：本机 `~/.local/bin/clang-tidy` 是 **22.1.8**（pip wheel 装在 `~/.local/venv-tidy`，软链进 `~/.local/bin`）。21 以下没有 `modernize-use-scoped-lock` 这类新 check，编辑器（clice 自带 22）能看见而 CLI 看不见，两边就会各说各话。入口：`cmake --build build --target lint`（CMake 里 `find_program` 依次找 `clang-tidy-22` / `clang-tidy-21` / `clang-tidy`）。
- **tidy 规则只有一份**：全部写在 `.clang-tidy`；`.clangd` 只剩编译参数与 `deps` 抑制（clice 直接读 `.clang-tidy`，不走 `.clangd`）。`HeaderFilterRegex` 写成 `^(/.*/llco/|llco/)?(include|tests|examples|bench)/`，同时适配相对/绝对路径并排除 `build/_deps`；**命令行 `-header-filter` 会被该配置覆盖**，不要在 CMake 里再传一份。被禁用的 check 及其项目级理由列在 `.clang-tidy` 顶部。
- **锁一律 `std::scoped_lock`**（单锁时与 `lock_guard` 生成代码相同，多锁时不必换写法）。
- **没有 `std::execution`**：本机 libc++ 的 `<execution>` 只有并行算法，没有 P2300。
- **gtest 本机没装**：走 `FetchContent` 固定 tag（GitHub 可达）；benchmark 自写，不引 google/benchmark。
- **atomic_queue v1.9.4**（MIT，header-only）：
  - **必须 ≥ v1.9.4**：v1.9.3 在 C++20/23 下编译不过（`Rollback` 构造函数）。
  - 用 `AtomicQueue2`（state-array），**不要用** `AtomicQueue`：后者用 `T{}`（空句柄）当空槽标记，推空句柄会 assert/hang。
  - 容量是编译期模板参数，默认向上取整到 2 的幂；要精确用 `MINIMIZE_CONTENTION=false`。
  - `try_push` / `try_pop` 返回 `bool` 且 `[[nodiscard]]`；失败时 `try_push` 不消费元素、`try_pop` 不动出参；阻塞版是纯自旋，无超时/取消。
  - 本机实测：`AtomicQueue2<std::coroutine_handle<>, 8192>` 4 生产者 × 4 消费者 × 25000 句柄，无丢失、无重复。
- **io_uring / eventfd**：liburing 头 2.10 / 运行库 `.so.2` = 2.5（可用；`-luring` 挂在 INTERFACE 库上，`ulimit -l` = 64MB → 约 7954 个 64-entry ring，够用）。
  - **`io_uring_register_eventfd_async` 在本机完全不通知**：内核只对 io-wq worker 上下文里的完成写 fd，超时（hrtimer）与管道 read（task work）实测都唤不醒，改用普通注册；普通注册对同步完成的 op 也写 fd，所以每次 submit 后还是要 peek 一次（ADR-0003）。
  - 一个 ring 只能注册一个 eventfd，重复注册返回 `-EBUSY`：engine 的 ring 跨 `start`/`stop` 复用，`stop()` 先 `io_uring_unregister_eventfd` 再 close。
  - 实测：`read(eventfd)` 既能被内核的完成通知唤醒，也能被其它线程的 `write` 唤醒；一次通知可能对应多个完成；被唤醒时也可能什么都没有。
  - `io_uring_wait_cqe` 返回 `-EINTR` 且不重试——这也是不用它做阻塞点的原因之一（ADR-0003）。
  - **`get_sqe()` 不清 `user_data`**（只清 `flags/ioprio/rw_flags/buf_index/personality/file_index/addr3/__pad2[0]`，槽位重用时带着旧值）：无 awaiter 的 op 必须显式 `set_data(nullptr)`，awaiter 每次都要 `set_data(this)`。
  - **空 `submit()` 不进内核**（200 次触发 0 次 `io_uring_enter`，2.62 ns/次），而且提交即还槽（`khead` 前进，不必等 reap）：所以"每轮 submit + SQ 满时冲刷"是免费的。`io_uring_sq_ready()` 就是 `sqe_tail - *khead`（已填未提交）。
  - **提交 op 的线程一退出，内核就取消这个 op**（`-ECANCELED`，实测 `res=-125`）：停机排空必须发生在提交线程上。`io_uring_queue_exit` 同样不等也不取消（有 op 未完成时 37 µs 返回）。
  - **`IORING_OP_WRITE` 在 socket 上会 SIGPIPE**：peer 已 RST 时 `res=-32` 且信号真的投递（SIG_DFL 子进程被信号 13 杀死）；`IORING_OP_SEND` 在 flags=0 时就已抑制，`io::send` 仍显式带 `MSG_NOSIGNAL`。
  - `prep_accept` 的 flags 只作用于新 socket（`SOCK_NONBLOCK|SOCK_CLOEXEC`），不影响 accept 本身；`accept(NULL, NULL)` 合法；`prep_connect` 在提交时拷走地址，阻塞/非阻塞 socket 都能用。
  - `prep_cancel_fd` 能打断 pending accept：cancel 的 CQE 先到，目标随后（`-ECANCELED`）。带 `IORING_ASYNC_CANCEL_ALL` 时 cancel 的 `res` 是被取消的个数（同 fd 上 2 个未完成 read 就是 `2`），没有可取消的 op 时是 `0`；不带 `ALL` 时只停第一个匹配项，成功返回 `0`，没找到返回 `-ENOENT`。按 fd 取消碰不到 timeout，停定时器要按 `user_data` 取消。
  - 本机 `nc` 是 OpenBSD netcat 1.226（`/usr/bin/nc`，另有 `/usr/bin/netcat`），没有 `ncat`/`socat`；loopback 的 connect + echo 实测可用。
- **M7 的普通入队唤醒测量**（历史数据，`strace -c -f`，1000 个任务）：`write` 1006 → 9、`read` 1009 → 14；饱和注入 10 万次 push 只唤醒 1 次。该测量不能代表新增的 idle handoff 路径：后者 claim 后无条件 signal，当前性能需重新实测。
- **测试统一 30s 超时**：`gtest_discover_tests(... PROPERTIES TIMEOUT 30)`。M5 起有阻塞原语，实现写错会让用例挂死而不是失败，超时至少能让 ctest 报出来。
- **可视化**：本机 `perf` 无法录 sched tracepoint（tracefs 只读、`perf_event_paranoid=2`、无 sudo），统一走 **Chrome Trace JSON + Perfetto**。本机**没有** `trace_processor`（也没有 `perfetto` Python 模块），所以 trace 的结构校验用 `python3` + `json`，可视化只能人工把 `trace.json` 拖进 ui.perfetto.dev。

## 还没定、但已经给了默认值的两处

1. **spawn 的首次 resume 在哪里发生**：默认**入队后由 engine 线程执行**（post），而不是在调用线程上 eager start。语义单一、任何线程都能安全 spawn，代价是一次队列往返。
2. **`resume_on` 目标就是当前 engine 时是否短路**：默认**不短路**，照常入队（与 cppcoro 的 `resume_on` 一致），语义可预测。

## 未决与延伸（明确不做在近期）

work stealing、协作式取消（`stop_token` 传播）、优先级队列、手写 MPMC 队列替换 atomic_queue、队列满时的阻塞策略、TCP 和 UDP 之外的网络功能。这些都不影响当前的模块边界。

## 已知边界

- **scheduler 的生命周期与 submit 不并发**：`scheduler::init` / `stop` 只在启动与收尾调用，不得与 `submit` 并发——`init` 换的是整张 engine 表、`stop` 改的是 `m_running`，这些状态转换没有锁保护。
- **`engine_at(i)` 的前置条件**：要求 `i < size()`。debug 构建里是 `assert`（本仓库五套 preset 都是 Release，`NDEBUG` 下断言不生效），release 构建没有运行时检查；从未 `init` 就 `stop()` 之后再取 engine，或 `i` 越界，都是未定义行为。
- **`trace::flush` 只能在没有其它线程产生事件时调用**：典型时机是所有 engine 都已停止；lane 的 `push` 无锁，只往本线程缓冲里追加，flush 期间并发产生的事件会与写出竞争。
- **`stop()` 对自我续期的任务无界**：连接上待完成的 `recv` 会让 `running_io` 永不归零，`stop()` 就一直等；这类任务需要先 `io::cancel` 打断。未完成的 `io::timeout` 计入 `running_io`，所以长延时会让 `stop()` 等到到期。
- **engine 默认不绑核**：`scheduler::init(count)` 不传核表时，engine 线程由内核放置。隔离核机器（`isolcpus`）上隔离核没有周期性负载均衡，一个进程的所有 engine 线程会挤在同一个核上，多 engine 因此不扩展；要测扩展性或部署到这类机器，必须用 `init(count, cpus)` 显式绑核（ADR-0013）。
- **网络层边界**：IPv4 only（`connect` 收 `sockaddr_in`）；没有 `TCP_NODELAY`、没有连接数上限、没有连接级超时（`io::timeout` 只提供一个定时器 op，到期不会取消别的 op）。
- **队列满载**：`scheduler::submit` 未能 idle 直投且共享队列满时返回 `false` 并销毁帧；本地队列仍有空位也不会再尝试 busy engine。调用方必须检查返回值（ADR-0004 / ADR-0015）。
