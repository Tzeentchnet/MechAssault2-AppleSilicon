/* apple_frame_thread_qos raises only the calling thread, and RECOMP_FRAME_QOS=0 leaves it alone. */
#include "apple_frame_qos.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static void *child_thread(void *unused)
{
    (void)unused;
    CHECK(qos_class_self() != QOS_CLASS_USER_INTERACTIVE);   /* workers it starts are not raised too */
    return NULL;
}

static void *frame_thread(void *expect_raised)
{
    qos_class_t before = qos_class_self();
    CHECK(before != QOS_CLASS_USER_INTERACTIVE);
    apple_frame_thread_qos("test");
    CHECK(qos_class_self() == (expect_raised ? QOS_CLASS_USER_INTERACTIVE : before));
    pthread_t child;
    CHECK(pthread_create(&child, NULL, child_thread, NULL) == 0);
    pthread_join(child, NULL);
    return NULL;
}

int main(void)
{
    pthread_t thread;
    unsetenv("RECOMP_FRAME_QOS");
    CHECK(pthread_create(&thread, NULL, frame_thread, (void *)1) == 0);
    pthread_join(thread, NULL);
    setenv("RECOMP_FRAME_QOS", "0", 1);
    CHECK(pthread_create(&thread, NULL, frame_thread, NULL) == 0);
    pthread_join(thread, NULL);
    puts("frame_qos: ok");
    return 0;
}
