// Copyright (c) Meta Platforms, Inc. and affiliates.

/*

  Reference Cycle Garbage Collection
  ==================================

  Neil Schemenauer <nas@arctrix.com>

  Based on a post on the python-dev list.  Ideas from Guido van Rossum,
  Eric Tiedemann, and various others.

  http://www.arctrix.com/nas/python/gc/

  The following mailing list threads provide a historical perspective on
  the design of this module.  Note that a fair amount of refinement has
  occurred since those discussions.

  http://mail.python.org/pipermail/python-dev/2000-March/002385.html
  http://mail.python.org/pipermail/python-dev/2000-March/002434.html
  http://mail.python.org/pipermail/python-dev/2000-March/002497.html

  For a highlevel view of the collection process, read the collect
  function.

*/

#include "Python.h"
#include "pycore_gc_plugin.h"
#include "condvar.h"
#include "ws_deque.h"

#ifdef Py_DEBUG
_Thread_local int Ci_WSArray_TestAllocFails;
#endif

#ifdef MS_WINDOWS
// rand_r is only used to vary the starting victim for work stealing.
static unsigned int rand_r(unsigned int* seed) {
  *seed = *seed * 1664525u + 1013904223u;
  return *seed >> 1;
}
#endif

#if defined(__x86_64__) || defined(__amd64) || defined(_M_X64)
#include <immintrin.h>

static inline void Ci_cpu_pause() {
  _mm_pause();
}

#else

static inline void Ci_cpu_pause() {}

#endif

#define GC_NEXT _PyGCHead_NEXT
#define GC_PREV _PyGCHead_PREV
#define AS_GC _Py_AS_GC
#define FROM_GC _Py_FROM_GC
#define NEXT_MASK_UNREACHABLE _PyGC_NEXT_UNREACHABLE
#define PREV_MASK_COLLECTING _PyGC_PREV_MASK_COLLECTING

typedef struct Ci_ParGCState Ci_ParGCState;

static inline void gc_clear_collecting(PyGC_Head* g) {
  g->_gc_prev &= ~PREV_MASK_COLLECTING;
}

static inline Py_ssize_t gc_get_refs(PyGC_Head* g) {
  return (Py_ssize_t)(g->_gc_prev >> _PyGC_PREV_SHIFT);
}

#define MUTEX_INIT(mut)                             \
  if (PyMUTEX_INIT(&(mut))) {                       \
    Py_FatalError("PyMUTEX_INIT(" #mut ") failed"); \
  };
#define MUTEX_FINI(mut)                             \
  if (PyMUTEX_FINI(&(mut))) {                       \
    Py_FatalError("PyMUTEX_FINI(" #mut ") failed"); \
  };
#define MUTEX_LOCK(mut)                             \
  if (PyMUTEX_LOCK(&(mut))) {                       \
    Py_FatalError("PyMUTEX_LOCK(" #mut ") failed"); \
  };
#define MUTEX_UNLOCK(mut)                             \
  if (PyMUTEX_UNLOCK(&(mut))) {                       \
    Py_FatalError("PyMUTEX_UNLOCK(" #mut ") failed"); \
  };

#define COND_INIT(cond)                             \
  if (PyCOND_INIT(&(cond))) {                       \
    Py_FatalError("PyCOND_INIT(" #cond ") failed"); \
  };
#define COND_FINI(cond)                             \
  if (PyCOND_FINI(&(cond))) {                       \
    Py_FatalError("PyCOND_FINI(" #cond ") failed"); \
  };
#define COND_BROADCAST(cond)                             \
  if (PyCOND_BROADCAST(&(cond))) {                       \
    Py_FatalError("PyCOND_BROADCAST(" #cond ") failed"); \
  };
#define COND_SIGNAL(cond)                             \
  if (PyCOND_SIGNAL(&(cond))) {                       \
    Py_FatalError("PyCOND_SIGNAL(" #cond ") failed"); \
  };
#define COND_WAIT(cond, mut)                        \
  if (PyCOND_WAIT(&(cond), &(mut))) {               \
    Py_FatalError("PyCOND_WAIT(" #cond ") failed"); \
  };

static PyMUTEX_T ci_log_lock;
static int ci_log_lock_initialized = 0;

#define CI_LOG_DISABLED 0
#define CI_LOG_STAT 25
#define CI_LOG_DEBUG 50
#define CI_LOG_TRACE 100

#ifndef CI_LOG_LEVEL
#define CI_LOG_LEVEL CI_LOG_DISABLED
#endif

// Must only be called from a python thread with the GIL held
#define CI_INIT_LOGGING()                           \
  do {                                              \
    if (CI_LOG_LEVEL && !ci_log_lock_initialized) { \
      MUTEX_INIT(ci_log_lock);                      \
      ci_log_lock_initialized = 1;                  \
    }                                               \
  } while (0)

#define CI_VLOG(level, ...)                                            \
  do {                                                                 \
    if (level <= CI_LOG_LEVEL) {                                       \
      MUTEX_LOCK(ci_log_lock);                                         \
      fprintf(stderr, "PARGC: T%lu -- ", PyThread_get_thread_ident()); \
      fprintf(stderr, __VA_ARGS__);                                    \
      fprintf(stderr, "\n");                                           \
      MUTEX_UNLOCK(ci_log_lock);                                       \
    }                                                                  \
  } while (0)

#define CI_DLOG(...) CI_VLOG(CI_LOG_DEBUG, __VA_ARGS__)
#define CI_STAT(...) CI_VLOG(CI_LOG_STAT, __VA_ARGS__)
#define CI_TRACE(...) CI_VLOG(CI_LOG_TRACE, __VA_ARGS__)

// A portable semaphore
typedef struct {
  size_t tokens_left;
  PyMUTEX_T lock;
  PyCOND_T cond;
} Ci_Sema;

static void Ci_Sema_Init(Ci_Sema* sema) {
  sema->tokens_left = 0;
  MUTEX_INIT(sema->lock);
  COND_INIT(sema->cond);
}

static void Ci_Sema_Post(Ci_Sema* sema, size_t tokens) {
  MUTEX_LOCK(sema->lock);
  sema->tokens_left += tokens;
  for (size_t i = 0; i < tokens; i++) {
    COND_SIGNAL(sema->cond);
  }
  MUTEX_UNLOCK(sema->lock);
}

static void Ci_Sema_Wait(Ci_Sema* sema) {
  MUTEX_LOCK(sema->lock);
  while (sema->tokens_left == 0) {
    COND_WAIT(sema->cond, sema->lock);
  }
  sema->tokens_left--;
  MUTEX_UNLOCK(sema->lock);
}

static void Ci_Sema_Fini(Ci_Sema* sema) {
  MUTEX_FINI(sema->lock);
  COND_FINI(sema->cond);
}

// A barrier coordinates arrival between N threads.
//
// All N threads must reach the barrier before it is lifted, unblocking all
// threads.
typedef struct {
  // Number of threads left to reach the barrier before it can be lifted.
  unsigned int num_left;

  // Total number of threads managed by the barrier
  unsigned int capacity;

  // The epoch advances once all threads reach the barrier; it
  // disambiguates spurious wakeups from true wakeups that happen once all
  // threads have reached the barrier.
  unsigned int epoch;

  PyMUTEX_T lock;
  PyCOND_T cond;
} Ci_Barrier;

static void Ci_Barrier_Init(Ci_Barrier* barrier, int capacity) {
  barrier->capacity = capacity;
  barrier->num_left = capacity;
  barrier->epoch = 0;
  MUTEX_INIT(barrier->lock);
  COND_INIT(barrier->cond);
}

static void Ci_Barrier_Fini(Ci_Barrier* barrier) {
  MUTEX_FINI(barrier->lock);
  COND_FINI(barrier->cond);
}

// Resets the barrier and unblocks everyone waiting on it. Called with the lock
// held.
static void Ci_Barrier_Lift(Ci_Barrier* barrier) {
  barrier->num_left = barrier->capacity;
  barrier->epoch++;
  COND_BROADCAST(barrier->cond);
}

// Wait for all threads to reach the barrier before continuing.
static void Ci_Barrier_Wait(Ci_Barrier* barrier) {
  MUTEX_LOCK(barrier->lock);
  barrier->num_left--;
  if (barrier->num_left == 0) {
    // We were the last one to get to the barrier; reset it and unblock
    // everyone else.
    Ci_Barrier_Lift(barrier);
  } else {
    unsigned int epoch = barrier->epoch;
    while (epoch == barrier->epoch) {
      COND_WAIT(barrier->cond, barrier->lock);
    }
  }
  MUTEX_UNLOCK(barrier->lock);
}

// Counts `n` threads that will never arrive as having reached the barrier.
static void Ci_Barrier_Skip(Ci_Barrier* barrier, unsigned int n) {
  MUTEX_LOCK(barrier->lock);
  barrier->num_left -= n;
  if (barrier->num_left == 0) {
    Ci_Barrier_Lift(barrier);
  }
  MUTEX_UNLOCK(barrier->lock);
}

// A slice of the GC list. This represents the half open interval [start, end)
typedef struct {
  PyGC_Head* start;
  PyGC_Head* end;
} Ci_GCSlice;

typedef struct {
  // The worker's portion of the GC list
  Ci_GCSlice gc_slice;

  Ci_WSDeque deque;

  // Counts the number of objects that were visited by the worker during the
  // subtract_refs phase of marking.
  unsigned long subtract_refs_load;

  // Counts the number of objects that were visited by the worker while
  // marking transitively reachable objects.
  unsigned long mark_load;

  unsigned long steal_attempts;
  unsigned long steal_successes;

  // Randomizes stealing order between workers
  unsigned int seed;

  Ci_ParGCState* par_gc;

  PyThread_ident_t thread_id;
  PyThread_handle_t handle;
} Ci_ParGCWorker;

struct Ci_ParGCState {
  const PyGCHostAPI* host;

  // Only use the parallel collector when collecting generations >= this
  // value.
  int min_gen;

  // Synchronizes all workers before marking reachable objects
  Ci_Barrier mark_barrier;

  atomic_int num_workers_marking;

  PyMUTEX_T steal_coord_lock;
  Ci_ParGCWorker* steal_coordinator;
  Ci_Sema steal_sema;

  // Set when a worker could not be started; the started workers then leave
  // after mark_barrier.
  atomic_int start_failed;

  // Set when a worker's deque could not grow during marking.
  atomic_int mark_failed;

#ifdef Py_DEBUG
  int fail_queue_growth;
#endif

  int num_workers;
  Ci_ParGCWorker workers[];
};

static int Ci_should_use_par_gc(Ci_ParGCState* par_gc, int gen) {
  return par_gc != NULL && gen >= par_gc->min_gen;
}

static inline int Ci_gc_is_collecting_atomic(PyGC_Head* g) {
  uintptr_t prev = atomic_load_explicit(
      (atomic_uintptr_t*)(&g->_gc_prev), memory_order_relaxed);
  return (prev & PREV_MASK_COLLECTING) != 0;
}

static inline void Ci_gc_get_collecting_and_finalized_atomic(
    PyGC_Head* g,
    int* collecting,
    int* finalized) {
  uintptr_t prev = atomic_load_explicit(
      (atomic_uintptr_t*)(&g->_gc_prev), memory_order_relaxed);
  *collecting = (prev & PREV_MASK_COLLECTING) != 0;
  *finalized = (prev & _PyGC_PREV_MASK_FINALIZED) != 0;
}

static inline void Ci_gc_decref_atomic(PyGC_Head* g) {
  atomic_fetch_sub_explicit(
      (atomic_uintptr_t*)(&g->_gc_prev),
      1 << _PyGC_PREV_SHIFT,
      memory_order_relaxed);
}

static inline int Ci_gc_is_collecting_and_reachable_atomic(
    PyGC_Head* g,
    int* finalized) {
  uintptr_t prev = atomic_load_explicit(
      (atomic_uintptr_t*)(&g->_gc_prev), memory_order_relaxed);
  *finalized = (prev & _PyGC_PREV_MASK_FINALIZED) != 0;
  return (prev >> _PyGC_PREV_SHIFT) && (prev & PREV_MASK_COLLECTING);
}

static inline void Ci_gc_mark_reachable_and_clear_collecting_atomic(
    PyGC_Head* g,
    int finalized) {
  assert(finalized == 0 || finalized == 1);
  uintptr_t val = (1 << _PyGC_PREV_SHIFT) | (finalized);
  atomic_store_explicit(
      (atomic_uintptr_t*)(&g->_gc_prev), val, memory_order_relaxed);
}

// These exact built-in traversals only enumerate references while the GIL
// owner holds the graph stable. Other traversals can require an attached
// thread state or use extension-specific scratch space.
static int Ci_worker_can_traverse(PyObject* obj) {
  return PyList_CheckExact(obj) || PyTuple_CheckExact(obj) || PyDict_CheckExact(obj);
}

static int Ci_worker_is_gc(PyObject* obj, Ci_ParGCWorker* worker) {
  PyTypeObject* type = Py_TYPE(obj);
  if (!_PyType_IS_GC(type) || _Py_IsImmortal(obj)) {
    return 0;
  }
  if (type->tp_is_gc != NULL && type->tp_is_gc != PyType_Type.tp_is_gc) {
    // An extension may require the GIL even to answer tp_is_gc.
    atomic_store(&worker->par_gc->mark_failed, 1);
    return 0;
  }
  return _PyObject_IS_GC(obj);
}

// Subtract an incoming ref to op
static int Ci_subtract_incoming_ref(PyObject* obj, Ci_ParGCWorker* worker) {
  worker->subtract_refs_load++;

  if (Ci_worker_is_gc(obj, worker)) {
    PyGC_Head* gc = AS_GC(obj);
    /* We're only interested in gc_refs for objects in the generation being
     * collected.
     */
    if (Ci_gc_is_collecting_atomic(gc)) {
      CI_TRACE("Subtracting incoming ref to %p", obj);
      Ci_gc_decref_atomic(gc);
    }
  }

  return 0;
}

static void Ci_ParGCWorker_SubtractRefs(Ci_ParGCWorker* worker) {
  Ci_GCSlice* slice = &worker->gc_slice;
  for (PyGC_Head* gc = slice->start; gc != slice->end; gc = GC_NEXT(gc)) {
    PyObject* op = FROM_GC(gc);
    if (!Ci_worker_can_traverse(op)) {
      continue;
    }
    Py_TYPE(op)->tp_traverse(op, (visitproc)Ci_subtract_incoming_ref, worker);
    worker->subtract_refs_load++;
  }
}

static int Ci_queue_obj_for_marking(PyObject* op, Ci_ParGCWorker* worker) {
  worker->mark_load++;
  if (!Ci_worker_is_gc(op, worker)) {
    CI_TRACE("%p not gc", op);
    return 0;
  }

  // Ignore objects in other generations and skip objects that were already
  // processed as part of marking transitively reachable objects.
  PyGC_Head* gc = AS_GC(op);
  int is_collecting, is_finalized;
  Ci_gc_get_collecting_and_finalized_atomic(gc, &is_collecting, &is_finalized);
  if (!is_collecting) {
    CI_TRACE("%p not collecting", op);
    return 0;
  }

  // Mark the object as being processed and reachable
  CI_TRACE("%p marked and queued", op);
  Ci_gc_mark_reachable_and_clear_collecting_atomic(gc, is_finalized);
  if (Ci_WSDeque_Push(&worker->deque, op) < 0) {
    // op will not be traversed, so the marking is incomplete.
    atomic_store(&worker->par_gc->mark_failed, 1);
  }

  return 0;
}

// Attempt to steal a work item from another worker
static PyObject* Ci_ParGCWorker_MaybeSteal(Ci_ParGCWorker* worker) {
  Ci_ParGCWorker* victims = worker->par_gc->workers;
  int num_victims = worker->par_gc->num_workers;
  int start = rand_r(&worker->seed) % num_victims;
  PyObject* obj = NULL;
  for (int i = 0; i < num_victims && obj == NULL; i++) {
    Ci_ParGCWorker* victim = &victims[(start + i) % num_victims];
    if (victim == worker) {
      continue;
    }
    obj = (PyObject*)Ci_WSDeque_Steal(&victim->deque);
  }
  worker->steal_attempts++;
  if (obj != NULL) {
    worker->steal_successes++;
  }
  return obj;
}

static void Ci_ParGCWorker_MarkGCSlice(Ci_ParGCWorker* worker) {
  // At this point the GC list contains a mix of objects that are definitely
  // reachable (gc_refs > 0) and that may be unreachable (gc_refs == 0).
  for (PyGC_Head* gc = worker->gc_slice.start; gc != worker->gc_slice.end;
       gc = GC_NEXT(gc)) {
    int is_finalized;
    if (Ci_gc_is_collecting_and_reachable_atomic(gc, &is_finalized)) {
      CI_TRACE("Marking %p from gc list slice", FROM_GC(gc));
      Ci_gc_mark_reachable_and_clear_collecting_atomic(gc, is_finalized);

      // This object is reachable. Mark anything reachable from it.
      PyObject* obj = FROM_GC(gc);
      if (!Ci_worker_can_traverse(obj)) {
        continue;
      }
      Py_TYPE(obj)->tp_traverse(
          obj, (visitproc)Ci_queue_obj_for_marking, worker);
    } else {
      CI_TRACE("Ignoring %p from gc list slice", FROM_GC(gc));
    }
    worker->mark_load++;
  }
}

typedef enum Ci_ParGCWorker_MarkState {
  CI_PGCW_MS_START,
  CI_PGCW_MS_MARK,
  CI_PGCW_MS_STEAL,
} Ci_ParGCWorker_MarkState;

// Process the object graph that is reachable from items in the worker's
// mark queue, attempting to steal new work when the queue becomes empty.
//
// This implements the state machine below:
//
//
//
//                          +----------+
//                          |          |
//                          v     q not empty
//                    +-----------+    |
//       +----------->| process q +----+
//       |            +--------+--+
//       |              ^      |
//    q not empty       |      |
//       |              |      |
//       |              |      |
//   +---+---+        stole  q empty       +------+
//   | start |          |      |           | done |
//   +---+---+          |      |           +------+
//       |              |      |              ^
//      q empty         |      v              |
//       |            +-+---------+      didn't steal
//       +----------->|   steal   +-----------+
//                    +-----------+
static void Ci_ParGCWorker_ProcessMarkQueueAndSteal(Ci_ParGCWorker* worker) {
  PyObject* obj = Ci_WSDeque_Take(&worker->deque);
  Ci_ParGCWorker_MarkState state = CI_PGCW_MS_START;

  while (1) {
    switch (state) {
      case CI_PGCW_MS_START: {
        if (obj == NULL) {
          state = CI_PGCW_MS_STEAL;
        } else {
          state = CI_PGCW_MS_MARK;
        }
        break;
      }

      case CI_PGCW_MS_MARK: {
        // Process mark queue
        while (obj != NULL) {
          CI_TRACE("Visiting %p from dequeue", obj);
          if (Ci_worker_can_traverse(obj)) {
            Py_TYPE(obj)->tp_traverse(
                obj, (visitproc)Ci_queue_obj_for_marking, worker);
          }
          obj = Ci_WSDeque_Take(&worker->deque);
        }
        state = CI_PGCW_MS_STEAL;
        break;
      }

      case CI_PGCW_MS_STEAL: {
        // Try to steal some work
        obj = Ci_ParGCWorker_MaybeSteal(worker);
        if (obj == NULL) {
          return;
        }
        state = CI_PGCW_MS_MARK;
        break;
      }

      default:
        abort();
    }
  }
}

#define CI_GC_BACKOFF_MIN 4
#define CI_GC_BACKOFF_MAX 12

// This clever implementation was stolen from Julia's parallel
// GC.
static void Ci_gc_steal_backoff(int* i) {
  if (*i < CI_GC_BACKOFF_MAX) {
    (*i)++;
  }
  for (int j = 0; j < (1 << *i); j++) {
    Ci_cpu_pause();
  }
}

static int Ci_ParGCWorker_TakeStealCoordinator(Ci_ParGCWorker* worker) {
  int success = 0;
  Ci_ParGCState* par_gc = worker->par_gc;
  MUTEX_LOCK(par_gc->steal_coord_lock);
  if (par_gc->steal_coordinator == NULL) {
    par_gc->steal_coordinator = worker;
    success = 1;
  }
  MUTEX_UNLOCK(par_gc->steal_coord_lock);
  return success;
}

static void Ci_ParGCWorker_DropStealCoordinator(Ci_ParGCWorker* worker) {
  Ci_ParGCState* par_gc = worker->par_gc;
  MUTEX_LOCK(par_gc->steal_coord_lock);
  assert(par_gc->steal_coordinator == worker);
  par_gc->steal_coordinator = NULL;
  MUTEX_UNLOCK(par_gc->steal_coord_lock);
}

#define CI_UNITS_PER_WORKER 1

static void Ci_ParGCWorker_CoordinateStealing(Ci_ParGCWorker* worker) {
  int backoff = CI_GC_BACKOFF_MIN;
  Ci_ParGCState* par_gc = worker->par_gc;
  size_t num_workers = par_gc->num_workers;
  while (1) {
    // Marking is finished if we're the only active worker
    int num_workers_marking = atomic_load(&par_gc->num_workers_marking);
    if (num_workers_marking == 1) {
      atomic_fetch_sub(&par_gc->num_workers_marking, 1);
      Ci_Sema_Post(&par_gc->steal_sema, num_workers - num_workers_marking);
      return;
    }

    // Compute available work
    size_t work_available = 0;
    for (size_t i = 0; i < num_workers; i++) {
      work_available += Ci_WSDeque_Size(&par_gc->workers[i].deque);
    }

    // Figure out how many workers need to be woken up
    if (work_available) {
      size_t num_workers_to_wake_up = work_available / CI_UNITS_PER_WORKER;
      size_t num_inactive_workers = num_workers - num_workers_marking;
      if (num_workers_to_wake_up > num_inactive_workers) {
        num_workers_to_wake_up = num_inactive_workers;
      }
      if (num_workers_to_wake_up > 0) {
        CI_DLOG(
            "Waking up %zu workers, %d active, %zu inactive\n",
            num_workers_to_wake_up,
            num_workers_marking,
            num_inactive_workers);
        // We need to increment the number of workers marking in the
        // coordinator, rather than in each worker, to avoid a race
        // condition where a worker is woken up but doesn't run before
        // the next time the coordinator checks the number of workers
        // marking. In that scenario, if the worker that was awakened
        // was the only other active worker then the coordinator would
        // incorrectly terminate marking because the numbers of workers
        // marking wouldn't have been updated.
        atomic_fetch_add(&par_gc->num_workers_marking, (int)num_workers_to_wake_up);
        Ci_Sema_Post(&par_gc->steal_sema, num_workers_to_wake_up);
      }
      return;
    }

    Ci_gc_steal_backoff(&backoff);
  }
}

static void Ci_ParGCWorker_MarkReachable(Ci_ParGCWorker* worker) {
  Ci_ParGCWorker_MarkGCSlice(worker);

  do {
    Ci_ParGCWorker_ProcessMarkQueueAndSteal(worker);

    if (Ci_ParGCWorker_TakeStealCoordinator(worker)) {
      CI_DLOG("Took steal coordinator");
      Ci_ParGCWorker_CoordinateStealing(worker);
      Ci_ParGCWorker_DropStealCoordinator(worker);
      CI_DLOG("Dropped steal coordinator");
    } else {
      // Wait until the coordinator wakes us up
      CI_DLOG("Waiting for coordinator");
      atomic_fetch_sub(&worker->par_gc->num_workers_marking, 1);
      Ci_Sema_Wait(&worker->par_gc->steal_sema);
    }
  } while (atomic_load(&worker->par_gc->num_workers_marking));
}

static void Ci_ParGCWorker_Run(void* arg) {
  Ci_ParGCWorker* worker = arg;
  Ci_ParGCState* par_gc = worker->par_gc;
#ifdef Py_DEBUG
  Ci_WSArray_TestAllocFails = par_gc->fail_queue_growth;
#endif

  CI_DLOG("Worker started");

  // Subtract outgoing references from all GC objects in the generation
  // being collected that refer to other objects in the same generation.
  worker->subtract_refs_load = 0;
  Ci_ParGCWorker_SubtractRefs(worker);

  // Wait until all other workers are finished subtracting refs, then
  // mark all reachable objects from objects that are known to be live.
  Ci_Barrier_Wait(&par_gc->mark_barrier);
  if (atomic_load(&par_gc->start_failed)) {
    return;
  }
  worker->mark_load = 0;
  worker->steal_attempts = 0;
  worker->steal_successes = 0;
  Ci_ParGCWorker_MarkReachable(worker);

  // Notify main thread that work is complete
  CI_DLOG("Worker done");
}

static int Ci_ParGCWorker_Init(
    Ci_ParGCWorker* worker,
    Ci_ParGCState* par_gc,
    unsigned int seed) {
  if (Ci_WSDeque_Init(&worker->deque) < 0) {
    return -1;
  }
  worker->gc_slice.start = NULL;
  worker->gc_slice.end = NULL;
  worker->subtract_refs_load = 0;
  worker->mark_load = 0;
  worker->par_gc = par_gc;
  worker->seed = seed;
  worker->thread_id = 0;
  return 0;
}

static void Ci_ParGCWorker_Fini(Ci_ParGCWorker* worker) {
  Ci_WSDeque_Fini(&worker->deque);
}

// Stolen from os_cpu_count_impl in posixmodule.c
static int Ci_get_num_processors() {
  int ncpu = 1;
#ifdef MS_WINDOWS
  ncpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#elif defined(__hpux)
  ncpu = mpctl(MPC_GETNUMSPUS, NULL, NULL);
#elif defined(HAVE_SYSCONF) && defined(_SC_NPROCESSORS_ONLN)
  ncpu = sysconf(_SC_NPROCESSORS_ONLN);
#elif defined(__VXWORKS__)
  ncpu = _Py_popcount32(vxCpuEnabledGet());
#elif defined(__DragonFly__) || defined(__OpenBSD__) || \
    defined(__FreeBSD__) || defined(__NetBSD__) || defined(__APPLE__)
  int mib[2];
  size_t len = sizeof(ncpu);
  mib[0] = CTL_HW;
  mib[1] = HW_NCPU;
  if (sysctl(mib, 2, &ncpu, &len, NULL, 0) != 0)
    ncpu = 1;
#endif
  return ncpu;
}

static int Ci_get_default_num_par_gc_threads() {
  int num_threads = Ci_get_num_processors() / 2;
  return num_threads > 0 ? num_threads : 1;
}

static Ci_ParGCState* Ci_ParGCState_New(const PyGCHostAPI* host) {
  int num_threads = Ci_get_default_num_par_gc_threads();
  if ((size_t)num_threads > (SIZE_MAX - sizeof(Ci_ParGCState)) / sizeof(Ci_ParGCWorker)) {
    return NULL;
  }
  Ci_ParGCState* par_gc = (Ci_ParGCState*)PyMem_RawCalloc(
      1, sizeof(Ci_ParGCState) + sizeof(Ci_ParGCWorker) * num_threads);
  if (par_gc == NULL) {
    return NULL;
  }
#ifdef Py_DEBUG
  const char* fail_queues = getenv("CINDERX_PARALLEL_GC_TEST_FAIL_QUEUES");
  Ci_WSArray_TestAllocFails = fail_queues != NULL && strcmp(fail_queues, "enable") == 0;
#endif
  for (size_t i = 0; i < num_threads; i++) {
    if (Ci_ParGCWorker_Init(&par_gc->workers[i], par_gc, (unsigned int)i) < 0) {
      for (size_t j = 0; j < i; j++) {
        Ci_ParGCWorker_Fini(&par_gc->workers[j]);
      }
      PyMem_RawFree(par_gc);
      return NULL;
    }
  }

  par_gc->host = host;
  par_gc->min_gen = 2;

  Ci_Barrier_Init(&par_gc->mark_barrier, num_threads);
  atomic_store(&par_gc->num_workers_marking, 0);

  MUTEX_INIT(par_gc->steal_coord_lock);
  par_gc->steal_coordinator = NULL;
  Ci_Sema_Init(&par_gc->steal_sema);

  par_gc->num_workers = num_threads;
#ifdef Py_DEBUG
  // "grow": the queues start out fine but cannot grow during marking.
  par_gc->fail_queue_growth = fail_queues != NULL && strcmp(fail_queues, "grow") == 0;
#endif

  CI_DLOG("Enabling parallel gc with %d threads", num_threads);

  return par_gc;
}

static void Ci_ParGCState_Destroy(void* ctx) {
  Ci_ParGCState* par_gc = ctx;
  Ci_Barrier_Fini(&par_gc->mark_barrier);
  MUTEX_FINI(par_gc->steal_coord_lock);
  Ci_Sema_Fini(&par_gc->steal_sema);

  for (size_t i = 0; i < par_gc->num_workers; i++) {
    Ci_ParGCWorker_Fini(&par_gc->workers[i]);
  }

  PyMem_RawFree(par_gc);
}

// Assign workers slices of the gc list `base` for processing
static void Ci_assign_worker_slices(
    Ci_ParGCWorker* workers,
    int num_workers,
    PyGC_Head* base,
    Py_ssize_t num_objects) {
  assert(num_objects >= num_workers);

  for (int i = 0; i < num_workers; i++) {
    workers[i].gc_slice.start = NULL;
    workers[i].gc_slice.end = NULL;
  }
  Py_ssize_t idx = 0;
  Py_ssize_t seen = 0;
  Py_ssize_t objs_per_slice = num_objects / num_workers;
  for (PyGC_Head* gc = GC_NEXT(base); gc != base; gc = GC_NEXT(gc)) {
    idx = seen / objs_per_slice;
    idx = idx < num_workers ? idx : num_workers - 1;
    if (workers[idx].gc_slice.start == NULL) {
      // Start a new slice and close the previous one
      workers[idx].gc_slice.start = gc;
      if (idx > 0) {
        workers[idx - 1].gc_slice.end = gc;
      }
    }
    seen++;
  }
  assert(idx == num_workers - 1);
  workers[idx].gc_slice.end = base;
}

static void Ci_report_load(Ci_ParGCWorker* workers, int num_workers) {
  CI_STAT(
      "%-17s  %-10s  %-13s  %-11s  %-11s  %-13s",
      "Thread ID",
      "mark load",
      "sub_refs load",
      "steal succs",
      "steal tries",
      "deque resizes");
  unsigned long total_mark_load = 0;
  unsigned long total_subtract_refs_load = 0;
  unsigned long total_steal_attempts = 0;
  unsigned long total_steals = 0;
  for (int i = 0; i < num_workers; i++) {
    Ci_ParGCWorker* w = &workers[i];
    CI_STAT(
        "T%-16llu  %-10lu  %-13lu  %-11lu  %-11lu  %-13d",
        w->thread_id,
        w->mark_load,
        w->subtract_refs_load,
        w->steal_successes,
        w->steal_attempts,
        Ci_WSDeque_GetNumResizes(&w->deque));
    total_mark_load += w->mark_load;
    total_subtract_refs_load += w->subtract_refs_load;
    total_steal_attempts += w->steal_attempts;
    total_steals += w->steal_successes;
  }
  CI_STAT("         total mark load: %lu", total_mark_load);
  CI_STAT("total subtract_refs load: %lu", total_subtract_refs_load);
  CI_STAT(
      "     steal success ratio: %lu/%lu (%.2f%%)",
      total_steals,
      total_steal_attempts,
      100.0 * total_steals / total_steal_attempts);
}

static void Ci_move_unreachable_parallel(
    PyGC_Head* base,
    PyGC_Head* unreachable) {
  // Visit all GC objects, moving anything with a refcount of 0 to unreachable,
  // and fix up prev pointers.
  PyGC_Head* prev = base;
  PyGC_Head* gc = GC_NEXT(base);
  while (gc != base) {
    if (gc_get_refs(gc) == 0) {
      // Splice gc out of base. The next iteration of the loop will fix up
      // the prev pointers.
      _PyGCHead_SET_NEXT(prev, GC_NEXT(gc));

      // Insert gc into unreachable.
      // We can't use gc_list_append() here because we use
      // NEXT_MASK_UNREACHABLE here.
      PyGC_Head* last = GC_PREV(unreachable);
      // NOTE: Since all objects in unreachable set has
      // NEXT_MASK_UNREACHABLE flag, we set it unconditionally.
      // But this may pollute the unreachable list head's 'next' pointer
      // too. That's semantically senseless but expedient here - the
      // damage is repaired when this function ends.
      last->_gc_next = (NEXT_MASK_UNREACHABLE | (uintptr_t)gc);
      _PyGCHead_SET_PREV(gc, last);
      gc->_gc_next = (NEXT_MASK_UNREACHABLE | (uintptr_t)unreachable);
      unreachable->_gc_prev = (uintptr_t)gc;

      gc = GC_NEXT(prev);
    } else {
      _PyGCHead_SET_PREV(gc, prev);
      gc_clear_collecting(gc);

      prev = gc;
      gc = GC_NEXT(gc);
    }
  }

  // base->_gc_prev must be last element remained in the list.
  _PyGCHead_SET_PREV(base, prev);
  // don't let the pollution of the list head's next pointer leak
  unreachable->_gc_next &= ~NEXT_MASK_UNREACHABLE;
}

static void Ci_restore_prev_ptrs(PyGC_Head* containers) {
  PyGC_Head* prev = containers;
  for (PyGC_Head* gc = GC_NEXT(containers); gc != containers;
       gc = GC_NEXT(gc)) {
    // Clear refcount saved in top bits (gc_refs)
    _PyGCHead_SET_PREV(gc, prev);
    // Clear the collecting bit
    gc_clear_collecting(gc);
    prev = gc;
  }
}

/* Deduce which objects among "base" are unreachable from outside the list in
   parallel and move them to 'unreachable'.

   This uses the same basic approach as `deduce_unreachable`, but parallelizes
   it across a number of worker threads. Figuring out the unreachable set is
   split across three conceptual phases:

   1. Iterate across the generation being collected and store each object's
      refcount in the `prev` field of the doubly linked list, called its
      `gc_refcount`.
   2. For each object in the generation being collected, subtract all of its
      outgoing references from the `gc_refcount` of other objects in the same
      generation. After this, all objects with a `gc_refcount` > 0 are
      reachable from outside of the generation being collected and are
      considered live.
   3. For each live object from (2), mark any objects that are transitively
      reachable as live (by setting their `gc_refcount` to a value > 0).
   4. All objects left in the generation being collected with a `gc_refcount`
      of 0 are unreachable.

   Step two of this process is parallelized roughly as follows:

   1. The main GC thread assigns each worker thread a slice of the GC list that
      it should process.
   2. The main GC thread wakes up each worker thread and waits for them all to
      finish.
   3. Each worker thread performs step (2) from above on its slice of the GC
list and notifies the main thread when its complete.

   The static partitioning approach has good (~linear) scaling properties when
   the number of outgoing references in each GC chunk is roughly equal, but can
   become imbalanced if a subset of the GC chunks contain objects with a
   disproportionate number of outgoing references (e.g. large lists or
   dictionaries). We can adapt the work stealing approach used below to provide
   better load balancing, should it become an issue.

   Parallelization of step three is divided between static partitioning and
   coordinated work stealing:

   1. Each worker thread processes its slice of the GC list, queuing objects
      that are reachable from live objects in the list for further processing.
   2. Each worker thread processes all of the objects in its queue, enqueuing
      newly discovered objects for further processing.
   3. Once the queue is empty, it attempts to steal work from other workers,
      returning to step (2) if it successfully steals work.
   4. When a worker fails to steal work it either becomes the steal coordinator
      or waits to be woken up by current coordinator, either because the
      coordinator thinks there is work to steal, or because marking has
      finished.

   The steal coordinator is responsible for ensuring that the number of workers
   that are attempting to steal work is proportional to the amount of work
   that is available to steal. This dramatically reduces the number of cycles
   that are wasted by workers that fail to steal work.

Contracts:

    * The "base" has to be a valid list with no mask set.

    * The "unreachable" list must be uninitialized (this function calls
      gc_list_init over 'unreachable').

IMPORTANT: This function leaves 'unreachable' with the NEXT_MASK_UNREACHABLE
flag set but it does not clear it to skip unnecessary iteration. Before the
flag is cleared (for example, by using 'clear_unreachable_mask' function or
by a call to 'move_legacy_finalizers'), the 'unreachable' list is not a normal
list and we can not use most gc_list_* functions for it. */
static Py_ssize_t Ci_deduce_unreachable_parallel(
    PyThreadState* tstate,
    int generation,
    PyGC_Head* base,
    PyGC_Head* unreachable,
    Py_ssize_t* reachable) {
  Ci_ParGCState* par_gc = tstate->interp->gc.plugin_ctx;
  const PyGCHostAPI* host = par_gc->host;
  if (!Ci_should_use_par_gc(par_gc, generation)) {
    return host->deduce_unreachable(base, unreachable, reachable);
  }

  Py_ssize_t num_objects = host->update_refs(base);
  if ((size_t)num_objects < par_gc->num_workers) {
    CI_DLOG(
        "Too few objects to justify parallel collection. Collecting serially.");
    // Restore the prev pointer of each node that was clobbered by update_refs
    Ci_restore_prev_ptrs(base);
    return host->deduce_unreachable(base, unreachable, reachable);
  }

  CI_DLOG("Starting parallel collection of %zd objects", num_objects);

  // Keep the host visitor identity for frames with embedded stack references.
  for (PyGC_Head* gc = GC_NEXT(base); gc != base; gc = GC_NEXT(gc)) {
    PyObject* obj = FROM_GC(gc);
    if (!Ci_worker_can_traverse(obj)) {
      Py_TYPE(obj)->tp_traverse(obj, host->visit_decref, obj);
    }
  }
  atomic_store(&par_gc->num_workers_marking, par_gc->num_workers);
  Ci_assign_worker_slices(
      par_gc->workers, par_gc->num_workers, base, num_objects);
  Ci_ParGCWorker* workers = par_gc->workers;
  size_t num_started = 0;
  for (; num_started < par_gc->num_workers; num_started++) {
    if (PyThread_start_joinable_thread(Ci_ParGCWorker_Run, &workers[num_started],
                                     &workers[num_started].thread_id,
                                     &workers[num_started].handle) < 0) {
      break;
    }
  }
  if (num_started < par_gc->num_workers) {
    CI_DLOG("Could not start a worker. Collecting serially.");
    atomic_store(&par_gc->start_failed, 1);
    Ci_Barrier_Skip(
        &par_gc->mark_barrier,
        (unsigned int)(par_gc->num_workers - num_started));
  }
  // The library may be unloaded immediately after the final collection.
  for (size_t i = 0; i < num_started; i++) {
    if (PyThread_join_thread(workers[i].handle) != 0) {
      Py_FatalError("could not join GC worker");
    }
  }
  if (atomic_exchange(&par_gc->start_failed, 0)) {
    Ci_restore_prev_ptrs(base);
    return host->deduce_unreachable(base, unreachable, reachable);
  }

  // Workers marked non-builtins reachable but deferred their traversals.
  // Complete the closure on the GIL owner, draining newly discovered objects
  // (of any type) until there are no outstanding edges.
  Ci_ParGCWorker* worker = &workers[0];
#ifdef Py_DEBUG
  Ci_WSArray_TestAllocFails = par_gc->fail_queue_growth;
#endif
  for (PyGC_Head* gc = GC_NEXT(base); gc != base; gc = GC_NEXT(gc)) {
    PyObject* obj = FROM_GC(gc);
    if (gc_get_refs(gc) && !Ci_worker_can_traverse(obj)) {
      Py_TYPE(obj)->tp_traverse(obj, (visitproc)Ci_queue_obj_for_marking, worker);
    }
  }
  PyObject* obj;
  while ((obj = Ci_WSDeque_Take(&worker->deque)) != NULL) {
    Py_TYPE(obj)->tp_traverse(obj, (visitproc)Ci_queue_obj_for_marking, worker);
  }

  if (atomic_load(&par_gc->mark_failed)) {
    CI_DLOG("Could not finish marking. Collecting serially.");
    atomic_store(&par_gc->mark_failed, 0);
    for (size_t i = 0; i < par_gc->num_workers; i++) {
      workers[i].deque.grow_failed = 0;
    }
    Ci_restore_prev_ptrs(base);
    return host->deduce_unreachable(base, unreachable, reachable);
  }

  host->list_init(unreachable);
  Ci_move_unreachable_parallel(base, unreachable);
  host->untrack_tuples(base);
  *reachable = host->list_size(base);

  if (CI_LOG_LEVEL) {
    Ci_report_load(par_gc->workers, par_gc->num_workers);
  }
  CI_DLOG("Done with parallel collection");
  return num_objects;
}


static int gc_init(PyInterpreterState* interp, const PyGCHostAPI* host, void** ctx) {
  if (host->struct_size < sizeof(*host)) {
    return -1;
  }
  CI_INIT_LOGGING();
  *ctx = Ci_ParGCState_New(host);
  return *ctx == NULL ? -1 : 0;
}

static Py_ssize_t gc_collect(PyThreadState* tstate, int gen, _PyGC_Reason reason) {
  Ci_ParGCState* par_gc = tstate->interp->gc.plugin_ctx;
  return par_gc->host->collect_generations(tstate, gen, reason, Ci_deduce_unreachable_parallel);
}

static void gc_allocated(PyThreadState* tstate, size_t size) {
  Ci_ParGCState* par_gc = tstate->interp->gc.plugin_ctx;
  par_gc->host->default_allocated(tstate, size);
}

static const PyGCSpec spec = {
    .struct_size = sizeof(PyGCSpec),
    .spec_abi_version = PyGC_SPEC_ABI_VERSION,
    .abi_flags = PyGC_ABI_GIL,
    .gc_abi_tag = PyGC_ABI_TAG,
    .name = "cinderx",
    .init = gc_init,
    .fini = Ci_ParGCState_Destroy,
    .methods = {.allocated = gc_allocated, .collect = gc_collect},
};

Py_EXPORTED_SYMBOL const PyGCSpec* PyGC_GetSpec(void) {
  return &spec;
}

Py_EXPORTED_SYMBOL const PyGCCatalog* PyGC_GetCatalogV1(void) {
  static const PyGCCatalogEntry entry = {"cinderx", &spec};
  static const PyGCCatalog catalog = {sizeof(catalog), 1, &entry};
  return &catalog;
}
