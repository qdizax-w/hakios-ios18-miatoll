/*
 * h264_sem.h: put before every file of OpenH264's (-include). Its events are named POSIX semaphores on Apple's systems,
 * which a sandboxed process may not make: they are libdispatch's here (h264_encoder.c has the functions).
 */
#pragma once
#include <semaphore.h>

#ifdef __APPLE__
#ifdef __cplusplus
extern "C" {
#endif
sem_t * darwin_sem_open(const char *name, int flags, ...);
int     darwin_sem_close(sem_t *s);
int     darwin_sem_unlink(const char *name);
int     darwin_sem_wait(sem_t *s);
int     darwin_sem_trywait(sem_t *s);
int     darwin_sem_post(sem_t *s);
#ifdef __cplusplus
}
#endif
#define sem_open        darwin_sem_open
#define sem_close       darwin_sem_close
#define sem_unlink      darwin_sem_unlink
#define sem_wait        darwin_sem_wait
#define sem_trywait     darwin_sem_trywait
#define sem_post        darwin_sem_post
#endif
