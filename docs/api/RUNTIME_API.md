# Runtime API

**Status:** `implemented`. Header: `include/zsched/zsched.h`.

## 1. Objects

```
zs_runtime_t ──► zs_device_t ──► zs_queue_t ──► commands
                      └───────► zs_buffer_t
                                zs_event_t (refcounted, may outlive its queue)
```

All handles are opaque. Ownership rules:

- one `create`/`alloc` per `destroy`/`free`;
- children before parents — **except** `zs_event_t`, which is refcounted;
- **buffers must outlive the commands referencing them.** `zs_buffer_free()`
  returns `ZS_ERR_BUSY` while pinned, so the rule is enforced, not just written
  down.

## 2. Minimal example

```c
zs_runtime_config_t rc; zs_runtime_config_init(&rc); rc.policy = "edf";
zs_runtime_t *rt; zs_runtime_create(&rt, &rc);

zs_device_t *dev; zs_device_open(rt, "sim0", &dev);

zs_queue_config_t qc; zs_queue_config_init(&qc);
qc.accelerator = "sim_scan";
qc.level = ZS_PREEMPT_RESTORE;      /* clamped to what the backend offers */
zs_queue_t *q; zs_queue_create(dev, &qc, &q);

zs_buffer_t *in, *out;
zs_buffer_alloc(dev, n * 4, &in);
zs_buffer_alloc(dev, n * 4, &out);

zs_job_desc_t job; zs_job_desc_init(&job);
job.input = in; job.output = out;
job.opcode = 2; job.hints.work_units = n;
job.hints.priority = ZS_PRIORITY_HIGH;
job.hints.deadline_ns = now_ns + 5000000;   /* absolute, CLOCK_MONOTONIC */

zs_event_t *ev;
zs_submit(q, &job, &ev);            /* asynchronous: does NOT launch */
zs_event_wait(ev, UINT64_MAX);
zs_cmd_stats_t st; zs_event_get_stats(ev, &st);
zs_event_release(ev);

zs_queue_destroy(q);                /* BEFORE freeing buffers */
zs_buffer_free(in); zs_buffer_free(out);
zs_device_close(dev); zs_runtime_destroy(rt);
```

## 3. Semantics worth knowing

| Call | Note |
| --- | --- |
| `zs_submit` | **asynchronous, and does not launch.** Returns `ZS_ERR_BUSY` when the bounded queue is full — that is backpressure, not an error to retry blindly. |
| `zs_event_wait` | MT-safe; several threads may wait on one event. `timeout_ns = 0` polls, `UINT64_MAX` blocks. |
| `zs_queue_suspend/resume` | Normally the scheduler's job; exposed for baselines and tests. Applies the deepest mechanism the level allows. |
| `zs_queue_set_preempt_level` | Returns `ZS_ERR_UNSUPPORTED` above the backend maximum. Requests via config are silently **clamped** instead. |
| `zs_runtime_set_policy` | Safe while work is in flight; a failed swap leaves the previous policy intact. |
| `zs_hints_t.weight` | **0 means "derive from priority"**, not "weight one". This ambiguity was a real bug. |

## 4. Hints are advisory and distrusted

`estimated_ns` is cross-checked against observed execution: the runtime keeps an
EMA of real execution time per queue and **prefers it over the client's claim**.
A client that understates its runtime cannot keep an SJF policy fooled past the
first command. Withholding a hint does not help either — `srpt` treats an
unknown estimate as "long". See `OPEN_RESEARCH_QUESTIONS.md` Q7.

## 5. Status codes

`ZS_OK`, `ZS_ERR_INVALID_ARG`, `NOMEM`, `NOT_FOUND`, `BUSY`, `TIMEOUT`,
`CANCELLED`, `IO`, `UNSUPPORTED`, `STATE`, `OVERFLOW`, `FAULT`, `SHUTDOWN`,
`QUOTA`, `INFEASIBLE`. Backend errors are **propagated verbatim**, not flattened,
so a transport failure is distinguishable from an accelerator fault.
