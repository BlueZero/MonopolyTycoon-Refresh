#include "bridge.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* A guest mutex occupies 24 bytes, including an entire Win32 critical
 * section. Native mutexes do not fit. Publish an immutable native pointer in
 * bytes 4..11 behind a 32-bit acquire/release marker. The guest's four-byte
 * alignment is sufficient for the marker; memcpy handles the native pointer.
 * Object destruction, as with pthreads itself, requires no concurrent users.
 */
enum {
    MUTEX_READY = 0x4d555458,
    COND_READY = 0x434f4e44,
    OBJECT_DESTROYED = 0x44454144
};

static pthread_mutex_t object_init_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t object_state(const void *guest)
{
    return __atomic_load_n((const uint32_t *)guest, __ATOMIC_ACQUIRE);
}

static void publish_object(void *guest, const void *native, uint32_t state)
{
    memcpy((char *)guest + 4, &native, sizeof native);
    __atomic_store_n((uint32_t *)guest, state, __ATOMIC_RELEASE);
}

static void *object_pointer(const void *guest)
{
    void *native;
    memcpy(&native, (const char *)guest + 4, sizeof native);
    return native;
}

static int new_mutex(pthread_mutex_t **out, const pthread_mutexattr_t *attr)
{
    int saved_errno = errno;
    pthread_mutex_t *native = malloc(sizeof *native);
    int error = native ? pthread_mutex_init(native, attr) : ENOMEM;
    if (error) free(native);
    else *out = native;
    errno = saved_errno;
    return error;
}

static pthread_mutex_t *mutex_object(void *guest, int *error)
{
    uint32_t state = object_state(guest);
    if (state == MUTEX_READY) return object_pointer(guest);
    if (state != 0) { *error = EINVAL; return NULL; }

    pthread_mutex_lock(&object_init_lock);
    state = object_state(guest);
    pthread_mutex_t *native = NULL;
    if (state == MUTEX_READY) {
        native = object_pointer(guest);
    } else if (state == 0) {
        /* i386 glibc's static normal/recursive/error-check/adaptive
         * initializers differ only in __kind, at byte offset 12. */
        int32_t kind;
        memcpy(&kind, (const char *)guest + 12, sizeof kind);
        pthread_mutexattr_t attr;
        *error = pthread_mutexattr_init(&attr);
        if (!*error) {
            *error = pthread_mutexattr_settype(&attr, (int)kind);
            if (!*error) *error = new_mutex(&native, &attr);
            pthread_mutexattr_destroy(&attr);
        }
        if (!*error) publish_object(guest, native, MUTEX_READY);
    } else {
        *error = EINVAL;
    }
    pthread_mutex_unlock(&object_init_lock);
    return native;
}

static pthread_cond_t *condition_object(void *guest, int *error)
{
    uint32_t state = object_state(guest);
    if (state == COND_READY) return object_pointer(guest);
    if (state != 0) { *error = EINVAL; return NULL; }

    pthread_mutex_lock(&object_init_lock);
    state = object_state(guest);
    pthread_cond_t *native = NULL;
    if (state == COND_READY) {
        native = object_pointer(guest);
    } else if (state == 0) {
        int saved_errno = errno;
        native = malloc(sizeof *native);
        *error = native ? pthread_cond_init(native, NULL) : ENOMEM;
        if (*error) { free(native); native = NULL; }
        else publish_object(guest, native, COND_READY);
        errno = saved_errno;
    } else {
        *error = EINVAL;
    }
    pthread_mutex_unlock(&object_init_lock);
    return native;
}

static uint64_t integer_result(int value)
{
    return (uint64_t)(int64_t)value;
}

/* Mutex attributes contain only native integer flags on both glibc ABIs.
 * They never contain a pointer, size_t, or a native-width thread identity. */
_Static_assert(sizeof(pthread_mutexattr_t) == 4, "i386 mutex attribute size");

uint64_t gate_pthread_mutexattr_init(const uint32_t *a)
{
    return integer_result(pthread_mutexattr_init(ptr(a[0])));
}

uint64_t gate_pthread_mutexattr_destroy(const uint32_t *a)
{
    return integer_result(pthread_mutexattr_destroy(ptr(a[0])));
}

uint64_t gate_pthread_mutexattr_settype(const uint32_t *a)
{
    return integer_result(pthread_mutexattr_settype(ptr(a[0]), (int32_t)a[1]));
}

uint64_t gate_pthread_mutex_init(const uint32_t *a)
{
    pthread_mutex_t *native = NULL;
    int error = new_mutex(&native, ptr(a[1]));
    if (!error) publish_object(ptr(a[0]), native, MUTEX_READY);
    return integer_result(error);
}

uint64_t gate_pthread_mutex_destroy(const uint32_t *a)
{
    void *guest = ptr(a[0]);
    int error = 0;
    pthread_mutex_lock(&object_init_lock);
    uint32_t state = object_state(guest);
    if (state == MUTEX_READY) {
        pthread_mutex_t *native = object_pointer(guest);
        error = pthread_mutex_destroy(native);
        if (!error) {
            __atomic_store_n((uint32_t *)guest, OBJECT_DESTROYED, __ATOMIC_RELEASE);
            int saved_errno = errno;
            free(native);
            errno = saved_errno;
        }
    } else if (state == 0) {
        /* Destroying an unused static initializer needs no native object. */
        __atomic_store_n((uint32_t *)guest, OBJECT_DESTROYED, __ATOMIC_RELEASE);
    } else {
        error = EINVAL;
    }
    pthread_mutex_unlock(&object_init_lock);
    return integer_result(error);
}

uint64_t gate_pthread_mutex_lock(const uint32_t *a)
{
    int error = 0;
    pthread_mutex_t *native = mutex_object(ptr(a[0]), &error);
    return integer_result(error ? error : pthread_mutex_lock(native));
}

uint64_t gate_pthread_mutex_unlock(const uint32_t *a)
{
    int error = 0;
    pthread_mutex_t *native = mutex_object(ptr(a[0]), &error);
    return integer_result(error ? error : pthread_mutex_unlock(native));
}

uint64_t gate_pthread_cond_broadcast(const uint32_t *a)
{
    int error = 0;
    pthread_cond_t *native = condition_object(ptr(a[0]), &error);
    return integer_result(error ? error : pthread_cond_broadcast(native));
}

uint64_t gate_pthread_cond_wait(const uint32_t *a)
{
    int error = 0;
    pthread_cond_t *condition = condition_object(ptr(a[0]), &error);
    pthread_mutex_t *mutex = error ? NULL : mutex_object(ptr(a[1]), &error);
    return integer_result(error ? error : pthread_cond_wait(condition, mutex));
}

struct GuestTimespec {
    int32_t seconds;
    int32_t nanoseconds;
};

uint64_t gate_pthread_cond_timedwait(const uint32_t *a)
{
    struct GuestTimespec guest;
    memcpy(&guest, ptr(a[2]), sizeof guest);
    struct timespec deadline = {
        .tv_sec = (time_t)guest.seconds,
        .tv_nsec = (long)guest.nanoseconds
    };
    int error = 0;
    pthread_cond_t *condition = condition_object(ptr(a[0]), &error);
    pthread_mutex_t *mutex = error ? NULL : mutex_object(ptr(a[1]), &error);
    /* Keep the absolute CLOCK_REALTIME deadline, including invalid
     * nanoseconds for pthreads to reject; never turn it into a duration. */
    return integer_result(error ? error : pthread_cond_timedwait(condition, mutex, &deadline));
}

uint64_t gate_pthread_self(const uint32_t *a)
{
    (void)a;
    /* Only self/equal cross the bridge: Linux TIDs supply distinct guest
     * identities without exposing or truncating native pthread_t values. */
    return (uint64_t)(uint32_t)gettid();
}

uint64_t gate_pthread_equal(const uint32_t *a)
{
    return a[0] == a[1];
}

uint64_t gate_clock_gettime(const uint32_t *a)
{
    struct timespec native;
    int result = clock_gettime((clockid_t)(int32_t)a[0], &native);
    if (result) return integer_result(result);
    if (native.tv_sec < INT32_MIN || native.tv_sec > INT32_MAX) {
        errno = EOVERFLOW;
        return integer_result(-1);
    }
    struct GuestTimespec guest = {
        .seconds = (int32_t)native.tv_sec,
        .nanoseconds = (int32_t)native.tv_nsec
    };
    memcpy(ptr(a[1]), &guest, sizeof guest);
    return 0;
}

uint64_t gate_time(const uint32_t *a)
{
    time_t native = time(NULL);
    if (native == (time_t)-1) return integer_result(-1);
    if (native < INT32_MIN || native > INT32_MAX) {
        errno = EOVERFLOW;
        return integer_result(-1);
    }
    int32_t guest = (int32_t)native;
    if (a[0]) memcpy(ptr(a[0]), &guest, sizeof guest);
    return (uint64_t)(int64_t)guest;
}

struct GuestTm {
    int32_t second, minute, hour, day, month, year;
    int32_t weekday, yearday, daylight, gmtoff;
    uint32_t zone;
};

/* glibc's tm_zone strings are native addresses. Intern low-memory copies
 * so returned guest tm structures remain valid across later conversions. */
struct ZoneName {
    struct ZoneName *next;
    char text[];
};
static struct ZoneName *zone_names;
static pthread_mutex_t zone_names_lock = PTHREAD_MUTEX_INITIALIZER;

static int guest_zone(const char *text, uint32_t *out)
{
    if (!text) { *out = 0; return 0; }
    int error = 0;
    pthread_mutex_lock(&zone_names_lock);
    struct ZoneName *zone = zone_names;
    while (zone && strcmp(zone->text, text)) zone = zone->next;
    if (!zone) {
        size_t length = strlen(text) + 1;
        zone = low_alloc(sizeof *zone + length);
        if (!zone) error = ENOMEM;
        else {
            memcpy(zone->text, text, length);
            zone->next = zone_names;
            zone_names = zone;
        }
    }
    if (!error) *out = word(zone->text);
    pthread_mutex_unlock(&zone_names_lock);
    return error;
}

static uint64_t calendar_time(const uint32_t *a, bool local)
{
    int32_t seconds;
    memcpy(&seconds, ptr(a[0]), sizeof seconds);
    time_t native_seconds = (time_t)seconds;
    struct tm native;
    struct tm *result = local ? localtime_r(&native_seconds, &native)
                             : gmtime_r(&native_seconds, &native);
    if (!result) return 0;
    if (native.tm_gmtoff < INT32_MIN || native.tm_gmtoff > INT32_MAX) {
        errno = EOVERFLOW;
        return 0;
    }
    struct GuestTm guest = {
        .second = (int32_t)native.tm_sec,
        .minute = (int32_t)native.tm_min,
        .hour = (int32_t)native.tm_hour,
        .day = (int32_t)native.tm_mday,
        .month = (int32_t)native.tm_mon,
        .year = (int32_t)native.tm_year,
        .weekday = (int32_t)native.tm_wday,
        .yearday = (int32_t)native.tm_yday,
        .daylight = (int32_t)native.tm_isdst,
        .gmtoff = (int32_t)native.tm_gmtoff
    };
    int error = guest_zone(native.tm_zone, &guest.zone);
    if (error) { errno = error; return 0; }
    memcpy(ptr(a[1]), &guest, sizeof guest);
    return a[1];
}

uint64_t gate_gmtime_r(const uint32_t *a)
{
    return calendar_time(a, false);
}

uint64_t gate_localtime_r(const uint32_t *a)
{
    return calendar_time(a, true);
}
