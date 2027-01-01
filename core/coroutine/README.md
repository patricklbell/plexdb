# Coroutines

What callers use; everything in a `detail` namespace is not part of the API.

| To                                             | Use                                                  |
|------------------------------------------------|------------------------------------------------------|
| write an asynchronous function                 | return a `Task<T>`, `co_await` it                    |
| write one that rarely has to wait              | a plain function: `finished_task(value)`, or call a coroutine |
| wait for several independent operations        | `co_await when_all(a(), b())`, `when_all(items, fn)` |
| run tasks alongside the caller                 | `JobSet`: `start`, then `join`                       |
| wait for another coroutine or an outside event | `WaitQueue`: `wait(q)`, `wait(q, condition)`         |
| keep others out across a `co_await`            | `LockGuard guard = co_await lock(mutex);`            |
| let other coroutines run                       | `co_await yield()`                                   |
| start from plain code                          | `run`, given how to block until an outside event     |

## Terms

- **Task**: the result of an asynchronous function. Awaiting it runs it as part of the caller.
- **Job**: a task started in a `JobSet`. It runs next to the caller, which goes on at once.
- **Main task**: the one given to `run`. It ends last: it joins every job first, which `run`
  asserts in debug builds.
- **Waiter**: a suspended coroutine's place in a `WaitQueue`, stored in its own frame.
- **Event loop**: run every ready coroutine, block until the outside world wakes one, repeat.

## Why it is more than `resume()`

Two properties need the machinery in `base.cppm`:

- **Wakes are deferred.** Waking queues a coroutine on the thread's scheduler rather than resuming
  it on the stack of whoever woke it. Otherwise a woken coroutine could free the object that woke
  it, change state in the middle of the waker's step, or nest resumes until the stack overflows.
- **Profiles and stacks stay readable.** A coroutine can suspend halfway through a Tracy zone, so
  `fiber.cppm` tells Tracy which coroutine is running. Debug builds also link each frame to its
  awaiter to print async stack traces. Both compile to nothing when disabled.

## Ending work early

A coroutine that has started runs to its end: there is no cancel, and destroying one while it waits
asserts. So code after a `co_await` always runs, and no `co_await` needs cleanup of its own.

Only an exception does destroy waiting coroutines, like everything else in the scopes it leaves: a
`JobSet` destroys the jobs it still has, newest first. Builds without exceptions never do.

Ending work early is therefore up to what it waits on. For example, an operation can fail, a
condition can also check a flag or a deadline, or the waiter can return an error and leave the
operation to finish unobserved. Whatever is still running has to be joined at some point, and what
it uses has to live until then.

## Waiting for a group

`when_all` returns once every task has finished, and rethrows the first exception. The tasks
interleave wherever they suspend, so it suits operations that do not depend on each other. It orders
nothing and nothing limits how many run at once: a caller with an unbounded list has to split it.
