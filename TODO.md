# CinderX GC port

The port starts from CinderX commit `6bbc182ad5d78a0a7edefa2ada65001f492143b8`. The plugin keeps the upstream worker slices, subtraction barrier, work-stealing deque and parallel marking algorithm. By default, generation 2 uses half the available processors, rounded down, with at least one worker. Younger generations and candidate sets smaller than the worker count use the host's serial collector. [Upstream ParallelGC source](https://github.com/facebookincubator/cinderx/tree/6bbc182ad5d78a0a7edefa2ada65001f492143b8/cinderx/ParallelGC)

## Required from the plugable-gc host

The following four entries are already in the private `PyGCHostAPI` in host commit `4aef9e6eafd`. The existing version 3 descriptor loads the plugin and its `init` checks the host table size before using these entries.

| Host API | What the plugin relies on |
|---|---|
| `collect_generations` with a `PyGCDeduce` callback | The host selects and merges generations and calls the plugin with a stable candidate list and the GIL held. The plugin returns the candidate count, survivor count and unreachable list. The host then promotes survivors, handles weakrefs, finalizers and resurrection, reclaims garbage and updates statistics. |
| `default_allocated` | Reuse the built-in allocation counter and scheduling policy. The host already decrements the same counter on deallocation. |
| `update_refs` | Prepare candidate GC headers and handle immortals exactly as the serial collector does before workers subtract internal references. |
| `visit_decref` | Traverse frames and other objects on the collecting thread with the host's actual subtraction visitor. The host uses visitor identity to recognize stack references whose refcounts are stored outside the object. |

The plugin also uses the existing `deduce_unreachable` serial fallback, list helpers, tuple untracking and per-interpreter `plugin_ctx`.

- [ ] **Host contract tests.** Exercise the candidate-list flags and counts on success and serial retry. Cover embedded stack references and immortal objects. Verify that an older, shorter host table fails cleanly and that the PEP 848 plugin still loads.

### Parallel `tp_traverse`

Upstream CinderX calls `tp_traverse` on native workers in two phases. During subtraction, each worker visits the outgoing references of its assigned candidates. During marking, workers follow edges from live objects, including objects taken from another worker's deque. On Meta Python 3.14 and later, each worker calls `_Ci_PySetTStateForGC` with the collecting thread's state before either phase. The collecting thread retains the GIL. [Upstream worker entry point](https://github.com/facebookincubator/cinderx/blob/6bbc182ad5d78a0a7edefa2ada65001f492143b8/cinderx/ParallelGC/parallel_gc.c#L2187-L2216)

The port uses the existing `tp_traverse(self, visit, arg)` signature. Workers traverse exact `list`, `tuple` and `dict` objects. For every other candidate, including subclasses, frames and extension objects, the GIL owner performs subtraction before workers start. After they join, it traverses reachable objects whose marking was deferred and follows newly discovered edges until the queue is empty. A separate check applies to each **referent**: if a worker would have to call a custom `tp_is_gc` to determine GC membership, the plugin restores the candidate list and retries serially. [Traversal eligibility](parallel_gc.c#L361-L379) · [Collection phases and fallback](parallel_gc.c#L1014-L1082)

The following changes would let more types participate in upstream-style parallel traversal:

- [ ] **Define worker eligibility for both slots.** Give the plugin a host-supported way to identify `tp_traverse` and `tp_is_gc` implementations that may run concurrently. Audit each implementation for read-only access to stable edges, thread-state lookups and shared scratch storage. Check the effective slots of subclasses. Keep unaudited extension callbacks on the GIL owner.
- [ ] **Specify worker access to interpreter state.** For slots that need interpreter-local data, define which read-only context the host can supply, how a worker obtains it and when it expires. Workers must finish before the host resumes reclamation. Simply exposing the collecting thread's `PyThreadState *` would leave concurrent access to its mutable fields unspecified.
- [ ] **Preserve frame stack-reference semantics.** During subtraction, `_PyGC_VisitStackRef` skips an embedded reference count when it recognizes the host's exact `visit_decref` callback. During marking, the same edge must be followed. Before enabling frame traversal on workers, give the host a way to distinguish those phases with the plugin's atomic subtraction visitor. Test a suspended frame whose locals keep a cycle alive, then release the frame and verify that the cycle is collected. [Host stack-reference handling](https://github.com/sergey-miryanov/cpython/blob/4aef9e6eafd/Python/gc.c#L465-L476)

## Remaining plugin work

- [ ] **Make the parallel path observable in tests.** Use the existing worker diagnostics to verify that a full collection completes in parallel. Exercise a live graph alternating between built-in containers and Python or extension instances, together with unreachable cycles. Check live weakrefs and collection counts.
- [ ] **Exercise recovery.** Force initial deque allocation failure, deque growth failure and partial worker startup. Verify that initialization fails cleanly or collection restores the list and retries serially, as appropriate. Run a second collection to catch stale barrier, deque or marking state. The debug build already accepts `CINDERX_PARALLEL_GC_TEST_FAIL_QUEUES=enable` and `grow` for the two allocation cases.
- [ ] **Verify worker lifetime.** Collect from a different Python thread, run simultaneous collections in isolated interpreters, and repeat interpreter creation and teardown. On POSIX, fork from another Python thread and collect in the child. Check that every started worker has joined before reclamation or library unload.
- [ ] **Build and test on Linux.** Add a reproducible shared-library build against the matching host, then run the GC and failure-path tests there. Also run the Windows release configuration.
- [ ] **Measure the port.** Compare `-X gc=default` with `-X gc=cinderx` on container-heavy and extension-heavy graphs. Record full-collection pause times, worker count and serial retries. Use the results to decide whether to expose upstream's minimum-generation and worker-count settings.

## Reproduce the Windows debug check

From this repository, with the matching x64 GIL-enabled debug host built in the sibling `plugable-gc` checkout, run:

```powershell
.\build.bat Debug
$python = '..\plugable-gc\PCbuild\amd64\python_d.exe'
$dll = (Resolve-Path .\build\cinderx_gc_d.dll).Path
& $python -X "gc-path=$dll" -X gc=cinderx -c "import gc; print(gc._collector)"
& $python -X "gc-path=$dll" -X gc=cinderx -m unittest -q test.test_gc
```
