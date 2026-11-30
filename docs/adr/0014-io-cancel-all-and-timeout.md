# 0014 · io::cancel 取消 fd 上的每一个 op，新增 io::timeout

**状态**：已接受

## 背景

`io/op.decl.hpp` 的注释一直写着「Cancels every op in flight on fd」，实现传的却是 `io_uring_prep_cancel_fd(sqe, m_fd, 0)`。`flags` 为 0 时内核只停掉第一个匹配的请求，同一 fd 上其余未完成 op 继续挂着。

判断依据用一个直接调 liburing 的小程序测出来（本机内核 6.18.40，liburing 2.10，不经过 llco）：

| 场景 | 取消请求的 `cqe->res` | 被取消目标的 `cqe->res` |
|---|---|---|
| `cancel_fd(fd, 0)`，同 fd 上 2 个未完成 read | `0` | 1 个 `-125 ECANCELED`，另 1 个正常完成 |
| `cancel_fd(fd, IORING_ASYNC_CANCEL_ALL)`，同 fd 上 2 个未完成 read | `2` | 2 个 `-125 ECANCELED` |
| `cancel_fd(fd, IORING_ASYNC_CANCEL_ALL)`，没有未完成 op | `0` | 无 |
| `cancel_fd(fd, 0)`，没有未完成 op | `-2 ENOENT` | 无 |
| `timeout(count = 0, 40 ms)` | 定时器 `-62 ETIME` | 无 |
| `timeout(count = 1)`，1 个 read 先完成 | 定时器 `0` | 无 |
| `timeout(count = 2)`，只有 1 个 read 完成 | 定时器 `-62 ETIME`，等满 60 ms | 无 |
| `cancel_fd(fd, IORING_ASYNC_CANCEL_ALL)` 时只有 1 个未完成 timeout | `0` | 定时器照常到期 `-62 ETIME` |
| `cancel64(awaiter 指针)` 打未完成的 timeout | `0` | 定时器 `-125 ECANCELED` |

llco 在此之前没有定时器 op，`to_kernel_time` 只是一个把 `nanoseconds` 转成 `__kernel_timespec` 的辅助函数。engine 线程上做延时只能 sleep 线程，同一 engine 上的其他任务会被一起挡住。

## 决策

`io::cancel` 一律带 `IORING_ASYNC_CANCEL_ALL`；新增 `io::timeout`，`count` 默认 0。

```cpp
auto cancel(ring &owner, int fd) -> cancel_awaiter;
auto timeout(ring &owner, std::chrono::nanoseconds duration, unsigned count = 0) -> timeout_awaiter;
```

四点约定：

1. **`cancel` 的返回值仍是 `expected<bool, error_code>`**。`res > 0` 为真（内核算出取消了几个），`res == 0` 为假（没有可取消的 op）。带 `ALL` 之后内核不再用 `-ENOENT` 表示「没找到」，原来那条特判一并删掉。
2. **到期算成功**。`-ETIME` 映射成 `true`，`res == 0`（`count` 个完成先到）映射成 `false`，其余负值进 `std::unexpected`。`count = 0` 时这个 op 只可能到期，返回值恒为 `true`。
3. **`__kernel_timespec` 按值存在 awaiter 里**，调用方只传 `std::chrono::nanoseconds`。awaiter 活在协程帧里，寿命覆盖到 completion，不会出现 deadline 已被销毁而 op 还没完成的情况。
4. **不做链式超时**（`IORING_OP_LINK_TIMEOUT`）。它要求被包装的 op 与 timeout 在同一次提交里以 `IOSQE_IO_LINK` 相邻，会改变「一个 op 一个 SQE」的提交方式；到期取消目标 op 的语义留给组合器里的败者取消一次做完。

## Considered Options

- **保留「取消第一个」，另加 `cancel_all`**：现有调用点只有 `listener::cancel()` 收尾和测试，没有一处需要「只取消一个」，多一套平行 API 没有调用方。
- **`cancel` 返回 `expected<unsigned, error_code>`**：两个调用点只关心成没成，数量可以从目标的 CQE 断言，不需要 API 吐出来。
- **`timeout` 返回 `expected<void>`，到期恒成功**：`count >= 1` 的「提前结束」分支无处可写，等于留一个不可达的返回值。
- **`stop()` 主动撤掉未完成的 timer**：要在 `ring` 里维护全部未完成 timeout 的登记表，与 ADR-0006 的「提交、完成、关停各一条路径」冲突；ADR-0006 也已经测出提交 op 的线程一退出，内核就把 op 判成 `-ECANCELED`。

## 后果

- `listener::cancel()` 现在打断该 fd 上全部未完成 op。同一条连接上同时挂着 `recv` 与 `send` 时，两个都会收到 `ECANCELED` 并各自恢复。
- timer 计入 `running_io()`，`stop()` 会等到它到期才返回。未完成的 timer 不受 `io::cancel(fd)` 影响（内核按 fd 取消时跳过 timeout），要打断只能按 `user_data` 取消，本次没有加这个接口。
- `count >= 1` 的语义是「本 ring 上任意 `count` 个完成」，同一 engine 上其他连接的完成也会让它提前结束。当延时时保持 `count = 0`。
- 测试新增 5 条：`io.cancel_cancels_every_running_op_on_fd`、`io.cancel_reports_nothing_running`、`io.timeout_completes_at_the_deadline`、`io.stop_waits_for_a_pending_timeout`、`io.timeout_reports_a_completion_that_arrives_first`。
