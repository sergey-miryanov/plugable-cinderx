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

The plugin also uses the existing `deduce_unreachable` serial fallback, list helpers, tuple untracking and per-interpreter `plugin_ctx`. Workers traverse exact lists, tuples and dicts while the collecting thread holds the GIL. The collecting thread handles other traversals. Encountering a custom `tp_is_gc` during worker traversal requests a serial retry.

- [ ] **Host contract tests.** Exercise the candidate-list flags and counts on success and serial retry. Cover embedded stack references and immortal objects. Verify that an older, shorter host table fails cleanly and that the PEP 848 plugin still loads.
- [ ] **Broader parallel traversal.** If profiles justify running additional types on workers, agree on a host contract for which traversal and GC-membership slots can run there, including interpreter state and synchronization. The current port runs without Meta's `_Ci_PySetTStateForGC` hook.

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
