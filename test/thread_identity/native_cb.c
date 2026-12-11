// T14: a thread that Python did not start calls a Python function 3 times.
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef void (*callback_t)(long);
static callback_t callback;

static void *run(void *arg) {
  (void)arg;
  for (int i = 0; i < 3; i++)
    callback(syscall(SYS_gettid));
  return NULL;
}

void call_from_native_thread(callback_t f) {
  callback = f;
  pthread_t t;
  pthread_create(&t, NULL, run, NULL);
  pthread_join(t, NULL);
}
