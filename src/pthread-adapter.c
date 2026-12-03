#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <assert.h>
#include <stdlib.h>
#include <time.h>
#include <signal.h>
#include <string.h>
#include <sys/sysconf.h>

#include "adapter-register.h"


/* glibc/Xlib clients (libxcb in particular) can end up with a stale
 * xcb_connection_t and hand the adapter an address such as 0xbac as a
 * pthread_cond_t*.  Anything below ADAPTER_MIN_PTHREAD_OBJECT_ADDRESS cannot
 * describe a user-space thread object, so reject it before it can reach a
 * native pthread call. */
#define ADAPTER_MIN_PTHREAD_OBJECT_ADDRESS 4096

static int adapter_pthread_object_is_valid(const void* object) {
  uintptr_t address = (uintptr_t)object;
  return address >= ADAPTER_MIN_PTHREAD_OBJECT_ADDRESS &&
         (address & (sizeof(uintptr_t) - 1)) == 0;
}

static void adapter_log_invalid_object(const char* kind, const void* object) {
  /* Rate-limited so a broken caller cannot flood logcat. */
  static volatile unsigned int logged = 0;
  if (logged < 8) {
    ++logged;
    adapter_log("pthread-adapter: invalid %s pointer %p, ignored", kind, object);
  }
}

/* ==========================================================================
 * 外部映射表：glibc 对象地址 -> bionic 对象
 *
 * 旧方案把 native 指针写进 glibc 对象的头 8 字节，依赖两个前提：
 *   1) 这个对象只由适配器使用；
 *   2) 谁都不会往首字里写别的东西。
 * 两个前提在实测中都不成立：
 *   - glibc pthread_cond_t 的首 8 字节是 __wseq（每 wait 一次加 2 的序号），
 *     glibc pthread_mutex_t 的首 4 字节是 __lock。只要有一处调用绕过适配器，
 *     首字就变成小整数，下一次调用解引用它就 SIGSEGV（hwcomposer 的
 *     fault 0xbac 即此）；"地址 >= 4096" 的校验也挡不住，__wseq 涨到
 *     0x1000 就正好落进看起来合法的区间。
 *   - 反过来，把指针写回 glibc 对象会毁掉 glibc 自己的状态；一旦等待方与
 *     唤醒方落在两个不同的 native cond 上，唤醒就永久丢失
 *
 * 现在改成：对象内存只读不写，映射全部放这张表里。init / destroy / 懒初始化
 * 只改表项；唯一带破坏性的情况是地址复用（对象释放后同一地址被新对象使用），
 * 那时用新条目覆盖旧条目并销毁旧 native 对象。
 *
 * 表用开放寻址 + 线性探测：删除留墓碑（obj=TOMBSTONE），插入时优先复用墓碑；
 * 填充率（含墓碑）到 3/4 就扩容并借机清掉墓碑。所有操作走一把 bionic 互斥锁
 * （本 so 自己的调用直接落 bionic，不会再进适配器，因此不存在递归）。
 * ========================================================================== */

#define ADAPTER_SLOT_TOMBSTONE 1u
#define ADAPTER_SLOT_INITIAL_CAPACITY 256u
#define ADAPTER_SLOT_WARN_LIVE_1 4096u
#define ADAPTER_SLOT_WARN_LIVE_2 16384u

struct adapter_slot {
  uintptr_t obj; /* 0 = 空槽（0 不是合法对象地址），TOMBSTONE = 墓碑 */
  void* native;
};

static struct adapter_slot* g_slot_table;
static size_t g_slot_capacity; /* 2 的幂 */
static size_t g_slot_fill;     /* 已占槽位数，含墓碑 */
static size_t g_slot_live;     /* 活跃映射数，仅用于泄漏告警 */
static pthread_mutex_t g_slot_lock = PTHREAD_MUTEX_INITIALIZER;

static inline size_t adapter_slot_hash(uintptr_t obj) {
  /* 对象至少 8 字节对齐，先丢掉恒为 0 的低 3 位，再做 64 位乘法散列 */
  uint64_t h = (uint64_t)(obj >> 3) * 0x9E3779B97F4A7C15ull;
  return (size_t)(h >> 17);
}

static void adapter_slot_warn_live_locked(void) {
  if (g_slot_live == ADAPTER_SLOT_WARN_LIVE_1 ||
      g_slot_live == ADAPTER_SLOT_WARN_LIVE_2) {
    adapter_log("pthread-adapter: %zu live objects in slot table "
                "(missing pthread_*_destroy?)",
                g_slot_live);
  }
}

/* 重新分配表；调用方必须持有 g_slot_lock。失败时保持原表不动。 */
static int adapter_slot_rehash_locked(size_t new_capacity) {
  struct adapter_slot* table = calloc(new_capacity, sizeof(*table));
  if (!table) {
    adapter_log("pthread-adapter: slot table grow to %zu failed", new_capacity);
    return -1;
  }
  const size_t mask = new_capacity - 1;
  size_t fill = 0;
  for (size_t i = 0; i < g_slot_capacity; i++) {
    const struct adapter_slot* old = &g_slot_table[i];
    if (!old->obj || old->obj == ADAPTER_SLOT_TOMBSTONE || !old->native) {
      continue;
    }
    size_t j = adapter_slot_hash(old->obj) & mask;
    while (table[j].obj) {
      j = (j + 1) & mask;
    }
    table[j].obj = old->obj;
    table[j].native = old->native;
    fill++;
  }
  free(g_slot_table);
  g_slot_table = table;
  g_slot_capacity = new_capacity;
  g_slot_fill = fill;
  g_slot_live = fill;
  return 0;
}

/* 调用方必须持有 g_slot_lock 且 g_slot_capacity != 0。 */
static int adapter_slot_grow_locked(void) {
  if (g_slot_capacity == 0) {
    return adapter_slot_rehash_locked(ADAPTER_SLOT_INITIAL_CAPACITY);
  }
  if (g_slot_fill * 4 >= g_slot_capacity * 3) {
    return adapter_slot_rehash_locked(g_slot_capacity * 2);
  }
  return 0;
}

/* 找到 obj 的槽位；不存在则返回插入位置（优先复用靠前的墓碑）。
 * 调用方必须持有 g_slot_lock 且 g_slot_capacity != 0。 */
static struct adapter_slot* adapter_slot_probe_locked(uintptr_t obj, int* found) {
  const size_t mask = g_slot_capacity - 1;
  size_t first_tombstone = (size_t)-1;
  for (size_t n = 0, i = adapter_slot_hash(obj) & mask; n < g_slot_capacity;
       n++, i = (i + 1) & mask) {
    struct adapter_slot* slot = &g_slot_table[i];
    if (slot->obj == obj) {
      *found = 1;
      return slot;
    }
    if (slot->obj == 0) { /* 空槽：说明 key 不存在，探测到此为止 */
      *found = 0;
      if (first_tombstone != (size_t)-1) {
        return &g_slot_table[first_tombstone];
      }
      return slot;
    }
    if (slot->obj == ADAPTER_SLOT_TOMBSTONE &&
        first_tombstone == (size_t)-1) {
      first_tombstone = i;
    }
  }
  *found = 0;
  if (first_tombstone != (size_t)-1) {
    return &g_slot_table[first_tombstone];
  }
  return NULL; /* 表满且无墓碑，正常不会被走到（有扩容兜底） */
}

static void* adapter_slot_lookup(uintptr_t obj) {
  pthread_mutex_lock(&g_slot_lock);
  void* native = NULL;
  if (g_slot_capacity) {
    int found = 0;
    struct adapter_slot* slot = adapter_slot_probe_locked(obj, &found);
    if (slot && found) {
      native = slot->native;
    }
  }
  pthread_mutex_unlock(&g_slot_lock);
  return native;
}

/* 插入（若已存在则不覆盖）。*existing 返回表里原有的对象，调用方负责销毁自己
 * 这次新建的那个。返回 0 成功，-1 内存不足。 */
static int adapter_slot_insert(uintptr_t obj, void* native, void** existing) {
  if (existing) {
    *existing = NULL;
  }
  int ret = 0;
  pthread_mutex_lock(&g_slot_lock);
  if (adapter_slot_grow_locked() != 0) {
    ret = -1;
  } else {
    int found = 0;
    struct adapter_slot* slot = adapter_slot_probe_locked(obj, &found);
    if (!slot) {
      ret = -1;
    } else if (found) {
      if (existing) {
        *existing = slot->native;
      }
    } else {
      if (slot->obj == 0) {
        g_slot_fill++;
      }
      slot->obj = obj;
      slot->native = native;
      g_slot_live++;
      adapter_slot_warn_live_locked();
    }
  }
  pthread_mutex_unlock(&g_slot_lock);
  return ret;
}

/* 覆盖式插入，返回被替换掉的旧对象（可能为 NULL）。pthread_*_init 用。 */
static void* adapter_slot_replace(uintptr_t obj, void* native) {
  void* old = NULL;
  pthread_mutex_lock(&g_slot_lock);
  if (adapter_slot_grow_locked() == 0) {
    int found = 0;
    struct adapter_slot* slot = adapter_slot_probe_locked(obj, &found);
    if (slot) {
      if (found) {
        old = slot->native;
        slot->native = native;
      } else {
        if (slot->obj == 0) {
          g_slot_fill++;
        }
        slot->obj = obj;
        slot->native = native;
        g_slot_live++;
        adapter_slot_warn_live_locked();
      }
    }
  }
  pthread_mutex_unlock(&g_slot_lock);
  return old;
}

/* 摘走映射（pthread_*_destroy 用），返回值交给调用方销毁。 */
static void* adapter_slot_take(uintptr_t obj) {
  void* native = NULL;
  pthread_mutex_lock(&g_slot_lock);
  if (g_slot_capacity) {
    int found = 0;
    struct adapter_slot* slot = adapter_slot_probe_locked(obj, &found);
    if (slot && found) {
      native = slot->native;
      slot->obj = ADAPTER_SLOT_TOMBSTONE;
      slot->native = NULL;
      if (native) {
        g_slot_live--;
      }
    }
  }
  pthread_mutex_unlock(&g_slot_lock);
  return native;
}

/* ---- 下面这套首字槽只服务 pthread_attr_t / pthread_rwlockattr_t。----
 * attrs 只会经由 pthread_attr_* 访问，且允许按值拷贝（拷贝后地址变了，用
 * 地址做 key 会失效），所以它们继续沿用"首字存 native 指针"的老办法。 */
static void* adapter_load_native_object(const void* object) {
  return (void*)__atomic_load_n((uintptr_t*)object, __ATOMIC_ACQUIRE);
}

static void adapter_store_native_object(void* object, void* native) {
  __atomic_store_n((uintptr_t*)object, (uintptr_t)native, __ATOMIC_RELEASE);
}

/* ---- 三类可等待对象的懒初始化 ---- */

#define mutex_kind_index_in_64bits_machine 4
#define BIONIC_MUTEX_KIND_MAX 2 /* NORMAL / RECURSIVE / ERRORCHECK */

static pthread_mutex_t* get_or_initialize_real_mutex(pthread_mutex_t* mutex) {
  if (!adapter_pthread_object_is_valid(mutex)) {
    adapter_log_invalid_object("mutex", mutex);
    return NULL;
  }
  pthread_mutex_t* real_mutex = (pthread_mutex_t*)adapter_slot_lookup((uintptr_t)mutex);
  if (real_mutex) {
    return real_mutex;
  }

  // 用户可能只用 PTHREAD_MUTEX_INITIALIZER 初始化、从不调 pthread_mutex_init，
  // 这里补一次懒初始化。kind 只能从 glibc 对象里读（只读，不写回），否则
  // 递归锁会退化成普通锁。
  int mutex_kind = ((const int*)mutex)[mutex_kind_index_in_64bits_machine];
  if (mutex_kind < 0 || mutex_kind > BIONIC_MUTEX_KIND_MAX) {
    mutex_kind = PTHREAD_MUTEX_DEFAULT;
  }
  pthread_mutex_t* native_mutex = malloc(sizeof(pthread_mutex_t));
  if (!native_mutex) {
    return NULL;
  }
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, mutex_kind);
  int ret = pthread_mutex_init(native_mutex, &attr);
  pthread_mutexattr_destroy(&attr);
  if (ret != 0) {
    free(native_mutex);
    return NULL;
  }
  void* existing = NULL;
  if (adapter_slot_insert((uintptr_t)mutex, native_mutex, &existing) != 0) {
    pthread_mutex_destroy(native_mutex);
    free(native_mutex);
    return NULL;
  }
  if (existing) { /* 另一个线程先建好了，用它的 */
    pthread_mutex_destroy(native_mutex);
    free(native_mutex);
    return (pthread_mutex_t*)existing;
  }
  return native_mutex;
}

static pthread_cond_t* get_or_initialize_real_cond(pthread_cond_t* cond) {
  if (!adapter_pthread_object_is_valid(cond)) {
    adapter_log_invalid_object("cond", cond);
    return NULL;
  }
  pthread_cond_t* real_cond = (pthread_cond_t*)adapter_slot_lookup((uintptr_t)cond);
  if (real_cond) {
    return real_cond;
  }

  pthread_cond_t* native_cond = malloc(sizeof(pthread_cond_t));
  if (!native_cond) {
    return NULL;
  }
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  int ret = pthread_cond_init(native_cond, &attr);
  if (ret != 0) {
    free(native_cond);
    return NULL;
  }
  void* existing = NULL;
  if (adapter_slot_insert((uintptr_t)cond, native_cond, &existing) != 0) {
    pthread_cond_destroy(native_cond);
    free(native_cond);
    return NULL;
  }
  if (existing) {
    pthread_cond_destroy(native_cond);
    free(native_cond);
    return (pthread_cond_t*)existing;
  }
  return native_cond;
}

static pthread_rwlock_t* get_or_initialize_real_rwlock(pthread_rwlock_t* rwlock) {
  if (!adapter_pthread_object_is_valid(rwlock)) {
    adapter_log_invalid_object("rwlock", rwlock);
    return NULL;
  }
  pthread_rwlock_t* real_rwlock = (pthread_rwlock_t*)adapter_slot_lookup((uintptr_t)rwlock);
  if (real_rwlock) {
    return real_rwlock;
  }

  pthread_rwlock_t* native_rwlock = malloc(sizeof(pthread_rwlock_t));
  if (!native_rwlock) {
    return NULL;
  }
  pthread_rwlockattr_t attr;
  pthread_rwlockattr_init(&attr);
  int ret = pthread_rwlock_init(native_rwlock, &attr);
  if (ret != 0) {
    free(native_rwlock);
    return NULL;
  }
  void* existing = NULL;
  if (adapter_slot_insert((uintptr_t)rwlock, native_rwlock, &existing) != 0) {
    pthread_rwlock_destroy(native_rwlock);
    free(native_rwlock);
    return NULL;
  }
  if (existing) {
    pthread_rwlock_destroy(native_rwlock);
    free(native_rwlock);
    return (pthread_rwlock_t*)existing;
  }
  return native_rwlock;
}

static int adapt_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
    void* (*start_routine) (void*), void* arg) {
    pthread_attr_t* real_attr = NULL;
    if (attr != NULL) {
        if (!adapter_pthread_object_is_valid(attr)) {
            adapter_log_invalid_object("attr", attr);
            return EINVAL;
        }
        real_attr = (pthread_attr_t*)adapter_load_native_object(attr);
        if (!real_attr) {
            return EINVAL;
        }
    }
    return pthread_create(thread, real_attr, start_routine, arg);
}

static int adapter_register_atfork(void (*__prepare)(void), void (*__parent)(void),
                                 void(*__child)(void), void* dso)
{
    return pthread_atfork(__prepare, __parent, __child);
}

static int adapt_pthread_kill(pthread_t thread, int sig) {
    if (thread == 0) {
        return ESRCH;
    }
    return pthread_kill(thread, sig);
}


static int adapt_pthread_attr_init(pthread_attr_t* attr) {
    if (!adapter_pthread_object_is_valid(attr)) {
        adapter_log_invalid_object("attr", attr);
        return EINVAL;
    }
    pthread_attr_t* real_attr = malloc(sizeof(pthread_attr_t));
    if (!real_attr) {
        return ENOMEM;
    }
    adapter_store_native_object(attr, real_attr);
    return pthread_attr_init(real_attr);
}

static int adapt_pthread_attr_destroy(pthread_attr_t* attr) {
    if (!adapter_pthread_object_is_valid(attr)) {
        adapter_log_invalid_object("attr", attr);
        return EINVAL;
    }
    pthread_attr_t* real_attr = (pthread_attr_t*)adapter_load_native_object(attr);
    if (!real_attr) {
        return EINVAL;
    }
    int ret = pthread_attr_destroy(real_attr);
    free(real_attr);
    adapter_store_native_object(attr, NULL);
    return ret;
}

static int adapt_pthread_attr_setdetachstate(pthread_attr_t* attr, int detachstate) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setdetachstate(real_attr, detachstate);
}

static int adapt_pthread_attr_getdetachstate(const pthread_attr_t* attr,
    int* detachstate) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getdetachstate(real_attr, detachstate);
}

static int adapt_pthread_attr_setschedpolicy(pthread_attr_t* attr, int policy) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setschedpolicy(real_attr, policy);
}

static int adapt_pthread_attr_getschedpolicy(const pthread_attr_t* attr, int* policy) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getschedpolicy(real_attr, policy);
}


static int adapt_pthread_attr_setschedparam(pthread_attr_t* attr,
    const struct sched_param* param) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setschedparam(real_attr, param);
}

static int adapt_pthread_attr_getschedparam(const pthread_attr_t* attr,
    struct sched_param* param) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getschedparam(real_attr, param);
}

static int adapt_pthread_attr_setstacksize(pthread_attr_t* attr, size_t stacksize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setstacksize(real_attr, stacksize);
}

static int adapt_pthread_attr_getstacksize(const pthread_attr_t* attr,
    size_t* stacksize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getstacksize(real_attr, stacksize);
}

static int adapt_pthread_attr_setstackaddr(pthread_attr_t* attr, void* stackaddr) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    size_t stacksize = 0;
    int ret = pthread_attr_getstack(real_attr, stackaddr, &stacksize);
    if (ret != 0) {
        return ret;
    }
    return pthread_attr_setstack(real_attr, stackaddr, stacksize);
}

static int adapt_pthread_attr_getstackaddr(const pthread_attr_t* attr,
    void** stackaddr) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    size_t stacksize = 0;
    return pthread_attr_getstack(real_attr, stackaddr, &stacksize);
}

static int adapt_pthread_attr_setstack(pthread_attr_t* attr,
    void* stackaddr, size_t stacksize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setstack(real_attr, stackaddr, stacksize);
}

static int adapt_pthread_attr_getstack(const pthread_attr_t* attr,
    void** stackaddr, size_t* stacksize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getstack(real_attr, stackaddr, stacksize);
}

static int adapt_pthread_attr_setguardsize(pthread_attr_t* attr, size_t guardsize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setguardsize(real_attr, guardsize);
}

static int adapt_pthread_attr_getguardsize(const pthread_attr_t* attr,
    size_t* guardsize) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getguardsize(real_attr, guardsize);
}

static int adapt_pthread_attr_setscope(pthread_attr_t* attr, int scope) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_setscope(real_attr, scope);
}

static int adapt_pthread_attr_getscope(const pthread_attr_t* attr, int* scope) {
    pthread_attr_t* real_attr = (pthread_attr_t*)*(uintptr_t*)attr;
    return pthread_attr_getscope(real_attr, scope);
}

static int adapt_pthread_getattr_np(pthread_t thread, pthread_attr_t* attr) {
    if (!adapter_pthread_object_is_valid(attr)) {
        adapter_log_invalid_object("attr", attr);
        return EINVAL;
    }
    pthread_attr_t* real_attr = malloc(sizeof(pthread_attr_t));
    if (!real_attr) {
        return ENOMEM;
    }
    adapter_store_native_object(attr, real_attr);
    return pthread_getattr_np(thread, real_attr);
}

static int adapt_pthread_mutex_init(pthread_mutex_t* restrict mutex,
                                    const pthread_mutexattr_t* restrict attr) {
  pthread_mutex_t* real_mutex = NULL;
  int pshared = PTHREAD_PROCESS_PRIVATE;
  int ret = EINVAL;
  if (!adapter_pthread_object_is_valid(mutex)) {
    adapter_log_invalid_object("mutex", mutex);
    return EINVAL;
  }
  if (attr != NULL) {
    pthread_mutexattr_getpshared(attr, &pshared);
  }
  if (pshared == PTHREAD_PROCESS_PRIVATE) {
    real_mutex = malloc(sizeof(pthread_mutex_t));
    if (!real_mutex) {
      return ENOMEM;
    }
    ret = pthread_mutex_init(real_mutex, attr);
    if (ret == 0) {
      /* 重初始化同一对象（或地址被复用）：覆盖旧条目并销毁旧的 native 锁 */
      pthread_mutex_t* old_mutex =
          (pthread_mutex_t*)adapter_slot_replace((uintptr_t)mutex, real_mutex);
      if (old_mutex && old_mutex != real_mutex) {
        pthread_mutex_destroy(old_mutex);
        free(old_mutex);
      }
    } else {
      free(real_mutex);
    }
  } else {
    adapter_log("pthread_mutex_init: Not support process shared mutex!");
  }
  return ret;
}

static int adapt_pthread_mutex_destroy(pthread_mutex_t* mutex) {
    if (!adapter_pthread_object_is_valid(mutex)) {
        adapter_log_invalid_object("mutex", mutex);
        return EINVAL;
    }
    pthread_mutex_t* real_mutex = (pthread_mutex_t*)adapter_slot_take((uintptr_t)mutex);
    if (!real_mutex) {
        return EINVAL;
    }
    int ret = pthread_mutex_destroy(real_mutex);
    free(real_mutex);
    return ret;
}

static int adapt_pthread_mutex_lock(pthread_mutex_t* mutex) {
    if (!mutex) {
        return 0;
    }
    pthread_mutex_t* real_mutex = get_or_initialize_real_mutex(mutex);
    if (!real_mutex) {
        return EAGAIN;
    }
    return pthread_mutex_lock(real_mutex);
}

static int adapt_pthread_mutex_unlock(pthread_mutex_t* mutex) {
    if (!adapter_pthread_object_is_valid(mutex)) {
        adapter_log_invalid_object("mutex", mutex);
        return 0;
    }
    pthread_mutex_t* real_mutex = (pthread_mutex_t*)adapter_slot_lookup((uintptr_t)mutex);
    if (!real_mutex) {
        return 0;
    }
    return pthread_mutex_unlock(real_mutex);
}

static int adapt_pthread_mutex_trylock(pthread_mutex_t* mutex) {
    if (!mutex) {
        return 0;
    }
    pthread_mutex_t* real_mutex = get_or_initialize_real_mutex(mutex);
    if (!real_mutex) {
        return EAGAIN;
    }
    return pthread_mutex_trylock(real_mutex);
}

static int adapt_pthread_mutex_timedlock(pthread_mutex_t* restrict mutex,
    const struct timespec* restrict abstime) {
    if (!mutex) {
        return 0;
    }
    pthread_mutex_t* real_mutex = get_or_initialize_real_mutex(mutex);
    if (!real_mutex) {
        return EAGAIN;
    }
    return pthread_mutex_timedlock(real_mutex, abstime);
}

static int adapt_pthread_cond_init(pthread_cond_t* restrict cond,
    const pthread_condattr_t* restrict attr) {
    pthread_cond_t* real_cond = NULL;
    int pshared = PTHREAD_PROCESS_PRIVATE;
    int ret = EINVAL;
    if (!adapter_pthread_object_is_valid(cond)) {
        adapter_log_invalid_object("cond", cond);
        return EINVAL;
    }
    if (attr != NULL) {
        pthread_condattr_getpshared(attr, &pshared);
    }
    if (pshared == PTHREAD_PROCESS_PRIVATE) {
        real_cond = malloc(sizeof(pthread_cond_t));
        if (!real_cond) {
            return ENOMEM;
        }
        ret = pthread_cond_init(real_cond, attr);
        if (ret == 0) {
            pthread_cond_t* old_cond =
                (pthread_cond_t*)adapter_slot_replace((uintptr_t)cond, real_cond);
            if (old_cond && old_cond != real_cond) {
                pthread_cond_destroy(old_cond);
                free(old_cond);
            }
        } else {
            free(real_cond);
        }
    }
    else {
        adapter_log("pthread_cond_init: Not support process shared conditional variables!");
    }
    return ret;
}

static int adapt_pthread_cond_destroy(pthread_cond_t* cond) {
    if (!adapter_pthread_object_is_valid(cond)) {
        adapter_log_invalid_object("cond", cond);
        return EINVAL;
    }
    pthread_cond_t* real_cond = (pthread_cond_t*)adapter_slot_take((uintptr_t)cond);
    if (!real_cond) {
        return EINVAL;
    }
    int ret = pthread_cond_destroy(real_cond);
    free(real_cond);
    return ret;
}

static int adapt_pthread_cond_broadcast(pthread_cond_t* cond) {
    pthread_cond_t* real_cond = get_or_initialize_real_cond(cond);
    if (!real_cond) {
        /* libxcb calls broadcast/signal on conds that may belong to an
         * already-destroyed connection.  Report success (no-op) instead of
         * an error: glibc callers assert the return value is 0 and would
         * abort the whole process. */
        return 0;
    }
    return pthread_cond_broadcast(real_cond);
}

static int adapt_pthread_cond_signal(pthread_cond_t* cond) {
    pthread_cond_t* real_cond = get_or_initialize_real_cond(cond);
    if (!real_cond) {
        /* xcb_in.c:943 _xcb_in_wake_up_next_reader() does
         * assert(pthread_cond_signal(...) == 0). */
        return 0;
    }
    return pthread_cond_signal(real_cond);
}

static int adapt_pthread_cond_timedwait(pthread_cond_t* restrict cond,
    pthread_mutex_t* restrict mutex,
    const struct timespec* restrict abstime) {
    pthread_cond_t* real_cond = get_or_initialize_real_cond(cond);
    pthread_mutex_t* real_mutex = get_or_initialize_real_mutex(mutex);
    if (!real_cond || !real_mutex) {
        return EINVAL;
    }
    return pthread_cond_timedwait(real_cond, real_mutex, abstime);
}

static int adapt_pthread_cond_wait(pthread_cond_t* restrict cond,
    pthread_mutex_t* restrict mutex) {
    pthread_cond_t* real_cond = get_or_initialize_real_cond(cond);
    pthread_mutex_t* real_mutex = get_or_initialize_real_mutex(mutex);
    if (!real_cond || !real_mutex) {
        return EINVAL;
    }
    return pthread_cond_wait(real_cond, real_mutex);
}

int adapt_pthread_condattr_setpshared(pthread_condattr_t* attr,
    int pshared) {
    int ret = pthread_condattr_setpshared(attr, pshared);
    if (ret != 0 || pshared != PTHREAD_PROCESS_PRIVATE) {
        return ret;
    }
    // Bionic don't clear the bit before operating or pshared
    // The first bit represents pshared.
    (*attr) &= ~1;
    return 0;
}

int adapt_pthread_condattr_setclock(pthread_condattr_t* attr,
    clockid_t clock_id) {
    // Only support CLOCK_REALTIME and CLOCK_MONOTONIC clock ids.
    int ret = pthread_condattr_setclock(attr, clock_id);
    if (ret != 0 || clock_id != CLOCK_REALTIME) {
        return ret;
    }
    // Bionic don't clear the bit before operating or clock_id
    // The second bit represents clock id.
    (*attr) &= ~2;
    return 0;
}

static int adapt_pthread_rwlock_init(pthread_rwlock_t* restrict rwlock,
                                     const pthread_rwlockattr_t* restrict attr) {
  pthread_rwlock_t* real_rwlock = NULL;
  pthread_rwlockattr_t* real_attr = NULL;
  int pshared = PTHREAD_PROCESS_PRIVATE;
  int ret = EINVAL;
  if (!adapter_pthread_object_is_valid(rwlock)) {
    adapter_log_invalid_object("rwlock", rwlock);
    return EINVAL;
  }
  if (attr != NULL) {
    if (!adapter_pthread_object_is_valid(attr)) {
      adapter_log_invalid_object("rwlockattr", attr);
      return EINVAL;
    }
    real_attr = (pthread_rwlockattr_t*)adapter_load_native_object(attr);
    if (!real_attr) {
      return EINVAL;
    }
    pthread_rwlockattr_getpshared(real_attr, &pshared);
  }
  if (pshared == PTHREAD_PROCESS_PRIVATE) {
    real_rwlock = malloc(sizeof(pthread_rwlock_t));
    if (!real_rwlock) {
      return ENOMEM;
    }
    ret = pthread_rwlock_init(real_rwlock, real_attr);
    if (ret == 0) {
      pthread_rwlock_t* old_rwlock =
          (pthread_rwlock_t*)adapter_slot_replace((uintptr_t)rwlock, real_rwlock);
      if (old_rwlock && old_rwlock != real_rwlock) {
        pthread_rwlock_destroy(old_rwlock);
        free(old_rwlock);
      }
    } else {
      free(real_rwlock);
    }
  } else {
    adapter_log("pthread_rwlock_init: Not support process shared lock!");
  }
  return ret;
}

static int adapt_pthread_rwlock_destroy(pthread_rwlock_t* rwlock) {
    if (!adapter_pthread_object_is_valid(rwlock)) {
        adapter_log_invalid_object("rwlock", rwlock);
        return EINVAL;
    }
    pthread_rwlock_t* real_rwlock = (pthread_rwlock_t*)adapter_slot_take((uintptr_t)rwlock);
    if (!real_rwlock) {
        return 0;
    }
    int ret = pthread_rwlock_destroy(real_rwlock);
    free(real_rwlock);
    return ret;
}

static int adapt_pthread_rwlock_unlock(pthread_rwlock_t* rwlock) {
    if (!adapter_pthread_object_is_valid(rwlock)) {
        adapter_log_invalid_object("rwlock", rwlock);
        return 0;
    }
    pthread_rwlock_t* real_rwlock = (pthread_rwlock_t*)adapter_slot_lookup((uintptr_t)rwlock);
    if (!real_rwlock) {
        return 0;
    }
    return pthread_rwlock_unlock(real_rwlock);
}

static int adapt_pthread_rwlock_trywrlock(pthread_rwlock_t* rwlock) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_trywrlock(real_rwlock);
}

static int adapt_pthread_rwlock_wrlock(pthread_rwlock_t* rwlock) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_wrlock(real_rwlock);

}

static int adapt_pthread_rwlock_rdlock(pthread_rwlock_t* rwlock) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_rdlock(real_rwlock);

}

static int adapt_pthread_rwlock_tryrdlock(pthread_rwlock_t* rwlock) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_tryrdlock(real_rwlock);

}

static int adapt_pthread_rwlock_timedrdlock(pthread_rwlock_t* restrict rwlock,
    const struct timespec* restrict abs_timeout) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_timedrdlock(real_rwlock, abs_timeout);
}

static int adapt_pthread_rwlock_timedwrlock(pthread_rwlock_t* restrict rwlock,
    const struct timespec* restrict abs_timeout) {
    pthread_rwlock_t* real_rwlock = get_or_initialize_real_rwlock(rwlock);
    if (!real_rwlock) { return EINVAL; }
    return pthread_rwlock_timedwrlock(real_rwlock, abs_timeout);
}

static int adapt_pthread_rwlockattr_init(pthread_rwlockattr_t* attr) {
    if (!adapter_pthread_object_is_valid(attr)) {
        adapter_log_invalid_object("rwlockattr", attr);
        return EINVAL;
    }
    pthread_rwlockattr_t* real_attr = malloc(sizeof(pthread_rwlockattr_t));
    if (!real_attr) {
        return ENOMEM;
    }
    adapter_store_native_object(attr, real_attr);
    return pthread_rwlockattr_init(real_attr);
}

static int adapt_pthread_rwlockattr_destroy(pthread_rwlockattr_t* attr) {
    if (!adapter_pthread_object_is_valid(attr)) {
        adapter_log_invalid_object("rwlockattr", attr);
        return EINVAL;
    }
    pthread_rwlockattr_t* real_attr = (pthread_rwlockattr_t*)adapter_load_native_object(attr);
    if (!real_attr) {
        return EINVAL;
    }
    int ret = pthread_rwlockattr_destroy(real_attr);
    free(real_attr);
    adapter_store_native_object(attr, NULL);
    return ret;
}

static int adapt_pthread_rwlockattr_getpshared(const pthread_rwlockattr_t
    * restrict attr, int* restrict pshared) {
    pthread_rwlockattr_t* real_attr = (pthread_rwlockattr_t*)*(uintptr_t*)attr;
    return pthread_rwlockattr_getpshared(real_attr, pshared);
}

static int adapt_pthread_rwlockattr_setpshared(pthread_rwlockattr_t* attr,
    int pshared) {
    pthread_rwlockattr_t* real_attr = (pthread_rwlockattr_t*)*(uintptr_t*)attr;
    return pthread_rwlockattr_setpshared(real_attr, pshared);
}

extern int pthread_setname_np(pthread_t thread, const char* name);
extern int pthread_getname_np(pthread_t thread, char* name, size_t len);

/* glibc sigset_t 为 1024 位 = 128 字节；bionic LP32 sigset_t 为 32 位 = 4 字节 */
static int adapt_pthread_sigmask(int how, const void *set, void *oldset) {
    uint32_t bionic_set = 0, bionic_oldset = 0;
    int ret;

    if (set) {
        /* 只取 glibc sigset_t 的前 32 位（低 32 个信号） */
        bionic_set = *(const uint32_t *)set;
    }

    ret = pthread_sigmask(how, set ? (const sigset_t *)&bionic_set : NULL,
                          oldset ? (sigset_t *)&bionic_oldset : NULL);

    if (oldset && ret == 0) {
        /* 将 bionic 的 4 字节结果零扩展到 glibc 的 128 字节 */
        memset(oldset, 0, 128);
        *(uint32_t *)oldset = bionic_oldset;
    }
    return ret;
}

static size_t adapt___pthread_get_minstack(const pthread_attr_t *attr) {
    (void)attr;
    /* 返回 bionic 的线程最小栈大小；bionic 默认栈为 1MB，
       但最小可用栈受 guard page 和 TLS 影响 */
    return (size_t)sysconf(_SC_THREAD_STACK_MIN);  /* 通常为 16384 */
}

static int adapt_pthread_cancel(pthread_t thread) {
    /* bionic 无原生取消；变通：发送 SIGUSR1，由调用方的信号处理器处理 */
    return pthread_kill(thread, SIGUSR1);
}

static struct glibc_adapter_t pthread_adapters[] = {
    ADAPT_INDIRECT(pthread_create),
    ADAPT_DIRECT(pthread_atfork),
    ADAPT_DIRECT(pthread_exit),
    ADAPT_INDIRECT(pthread_kill),
    ADAPT_DIRECT(pthread_join),
    ADAPT_DIRECT(pthread_detach),
    ADAPT_DIRECT(pthread_self),
    ADAPT_DIRECT(pthread_equal),
    ADAPT_DIRECT(pthread_getschedparam),
    ADAPT_DIRECT(pthread_setschedparam),
    ADAPT_DIRECT(pthread_once),
    ADAPT_DIRECT(pthread_key_create),
    ADAPT_DIRECT(pthread_key_delete),
    ADAPT_DIRECT(pthread_setspecific),
    ADAPT_DIRECT(pthread_getspecific),
    ADAPT_DIRECT(pthread_getcpuclockid),
    ADAPT_DIRECT(pthread_getname_np),
    ADAPT_DIRECT(pthread_setname_np),


    ADAPT_TO(__pthread_once, pthread_once),
    ADAPT_TO(__pthread_key_create, pthread_key_create),
    ADAPT_TO(__pthread_setspecific, pthread_setspecific),
    ADAPT_TO(__pthread_getspecific, pthread_getspecific),
    ADAPT_TO(__pthread_atfork, pthread_atfork),
    ADAPT_TO(__register_atfork, adapter_register_atfork),

    // thread attributes
    ADAPT_INDIRECT(pthread_attr_init),
    ADAPT_INDIRECT(pthread_attr_destroy),
    ADAPT_INDIRECT(pthread_attr_setdetachstate),
    ADAPT_INDIRECT(pthread_attr_getdetachstate),
    ADAPT_INDIRECT(pthread_attr_setschedpolicy),
    ADAPT_INDIRECT(pthread_attr_getschedpolicy),
    ADAPT_INDIRECT(pthread_attr_setschedparam),
    ADAPT_INDIRECT(pthread_attr_getschedparam),
    ADAPT_INDIRECT(pthread_attr_setstacksize),
    ADAPT_INDIRECT(pthread_attr_getstacksize),
    ADAPT_INDIRECT(pthread_attr_setstackaddr),
    ADAPT_INDIRECT(pthread_attr_getstackaddr),
    ADAPT_INDIRECT(pthread_attr_setstack),
    ADAPT_INDIRECT(pthread_attr_getstack),
    ADAPT_INDIRECT(pthread_attr_setguardsize),
    ADAPT_INDIRECT(pthread_attr_getguardsize),
    ADAPT_INDIRECT(pthread_attr_setscope),
    ADAPT_INDIRECT(pthread_attr_getscope),
    ADAPT_INDIRECT(pthread_getattr_np),

    // pthread mutex
    ADAPT_INDIRECT(pthread_mutex_init),
    ADAPT_INDIRECT(pthread_mutex_destroy),
    ADAPT_INDIRECT(pthread_mutex_lock),
    ADAPT_INDIRECT(pthread_mutex_unlock),
    ADAPT_INDIRECT(pthread_mutex_trylock),
    ADAPT_INDIRECT(pthread_mutex_timedlock),
    ADAPT_DIRECT(pthread_mutexattr_init),
    ADAPT_DIRECT(pthread_mutexattr_destroy),
    ADAPT_DIRECT(pthread_mutexattr_gettype),
    ADAPT_DIRECT(pthread_mutexattr_settype),
    ADAPT_DIRECT(pthread_mutexattr_getpshared),
    ADAPT_DIRECT(pthread_mutexattr_setpshared),
    ADAPT_DIRECT(pthread_mutexattr_getprotocol),
    ADAPT_DIRECT(pthread_mutexattr_setprotocol),

    // conditional variable
    ADAPT_INDIRECT(pthread_cond_init),
    ADAPT_INDIRECT(pthread_cond_destroy),
    ADAPT_INDIRECT(pthread_cond_broadcast),
    ADAPT_INDIRECT(pthread_cond_signal),
    ADAPT_INDIRECT(pthread_cond_wait),
    ADAPT_INDIRECT(pthread_cond_timedwait),
    ADAPT_DIRECT(pthread_condattr_init),
    ADAPT_DIRECT(pthread_condattr_destroy),
    ADAPT_DIRECT(pthread_condattr_getpshared),
    ADAPT_INDIRECT(pthread_condattr_setpshared),
    ADAPT_DIRECT(pthread_condattr_getclock),
    ADAPT_INDIRECT(pthread_condattr_setclock),

    // rwlock
    ADAPT_INDIRECT(pthread_rwlock_init),
    ADAPT_INDIRECT(pthread_rwlock_destroy),
    ADAPT_INDIRECT(pthread_rwlock_unlock),
    ADAPT_INDIRECT(pthread_rwlock_wrlock),
    ADAPT_INDIRECT(pthread_rwlock_rdlock),
    ADAPT_INDIRECT(pthread_rwlock_tryrdlock),
    ADAPT_INDIRECT(pthread_rwlock_trywrlock),
    ADAPT_INDIRECT(pthread_rwlock_timedrdlock),
    ADAPT_INDIRECT(pthread_rwlock_timedwrlock),
    ADAPT_INDIRECT(pthread_rwlockattr_init),
    ADAPT_INDIRECT(pthread_rwlockattr_destroy),
    ADAPT_INDIRECT(pthread_rwlockattr_setpshared),
    ADAPT_INDIRECT(pthread_rwlockattr_getpshared),

    ADAPT_INDIRECT(pthread_sigmask),
    ADAPT_TO(__pthread_barrier_init, pthread_barrier_init),
    ADAPT_INDIRECT(__pthread_get_minstack),
    ADAPT_INDIRECT(pthread_cancel),

};

void register_adapters_pthread() {
  /* mutex / cond / rwlock 的 native 对象存在外部映射表里，不再写回 glibc 对象
   * 的首字（见文件开头的说明）。这行日志用于确认部署的是 V0.0.9 及以后。 */
  adapter_log("pthread-adapter: external slot table enabled");
  REGISTER_ADAPTERS_BY_CLASS(pthread);
}
