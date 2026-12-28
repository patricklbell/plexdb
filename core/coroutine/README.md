# Coroutines

What callers use; everything in a `detail` namespace is not part of the API.

| To                                               | Use                                             |
|--------------------------------------------------|-------------------------------------------------|
| write an asynchronous function                   | return a `Task<T>`, `co_await` it               |
| write one that rarely has to wait                | return a `ValueTask<T>` from a plain function: the value, or a `Task` |
| wait for several independent operations          | `co_await when_all(a(), b())`, `when_all(items, fn)` |
| run a task alongside the caller                  | `Job` for one, `JobSet` for any number          |
| wait for another coroutine                       | `WaitQueue`, `Event`, `Mutex`                   |
| wait for the outside world (io_uring, a timer)   | `Awaitable`, which hands out a `Waker`          |
| let other coroutines run                         | `co_await yield()`                              |
| start from plain code                            | `run`, or `aio::run` with an event loop         |
| produce a lazy sequence without waiting          | `Generator`                                     |

## Why it is more than `resume()`

Three properties need the machinery in `base.cppm`:

- **Wakes are deferred.** `wake` queues a coroutine on the thread's scheduler rather than resuming
  it on the waker's stack. Otherwise a woken coroutine could free the object that woke it, change
  state in the middle of the waker's step, or nest resumes until the stack overflows.
- **Destroying a task cancels it.** A suspended frame can be destroyed at any time, for example when
  a connection closes. Its place in a queue (`Waiter`) lives in the frame and unlinks itself. If it
  had been woken but had not yet run, it passes the wake on so another waiter gets it.
- **Profiles and stacks stay readable.** A coroutine can suspend halfway through a Tracy zone, so
  `fiber.cppm` tells Tracy which coroutine is running. Debug builds also link each frame to its
  awaiter to print async stack traces. Both compile to nothing when disabled.

## Waiting for a group

`when_all` returns once every task has finished, and rethrows the first exception. The tasks
interleave wherever they suspend, so it suits operations that do not depend on each other, such as
reads of separate pages. It does not order writes, and nothing limits how many run at once: a caller
with an unbounded list has to split it.
