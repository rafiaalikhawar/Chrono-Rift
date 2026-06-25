#ifndef SHARED_HELPERS_H
#define SHARED_HELPERS_H

#include "shared.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define ROLL_SEED 240722
#define ROLL_LAST_THREE 722
#define ROLL_LAST_TWO 22

static inline const char* roll_balance_mode(void) {
    return "roll-seeded demo balance";
}

static inline int roll_player_base_damage(void) {
    return 12;
}

static inline int roll_enemy_base_damage(void) {
    return 12;
}

static inline int rand_range(unsigned int* seed, int lo, int hi) {
    if (hi <= lo) return lo;
    *seed = (*seed * 1103515245u) + 12345u;
    return lo + (int)((*seed / 65536u) % (unsigned int)(hi - lo + 1));
}

static inline int count_alive(const Entity* entities, int count) {
    int alive = 0;
    for (int i = 0; i < count; i++) {
        if (entities[i].alive) alive++;
    }
    return alive;
}

static inline void log_push(SharedState* s, const char* msg) {
    if (!s || !msg) return;

    pthread_mutex_lock(&s->log_mutex);
    int slot = s->log.head;
    snprintf(s->log.msgs[slot], LOG_MSG_LEN, "%s", msg);
    s->log.head = (s->log.head + 1) % LOG_SLOTS;
    if (s->log.count < LOG_SLOTS) s->log.count++;
    s->log.total_written++;
    pthread_mutex_unlock(&s->log_mutex);
}

/* Wall-clock time helper for stun duration guarantee */
static inline long long current_time_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) {
        perror("clock_gettime");
        return 0;
    }
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

static inline int sem_wait_retry_until_running(sem_t* sem, SharedState* s) {
    while (sem_wait(sem) < 0) {
        if (s && s->game_state != GAME_RUNNING) return -1;
    }
    return 0;
}

static inline void submit_action(SharedState* s, const ActionRequest* req) {
    if (!s || !req) return;

    pthread_mutex_lock(&s->action_mutex);
    s->pending_action = *req;
    s->pending_action.status = REQ_PENDING;
    pthread_mutex_unlock(&s->action_mutex);

    sem_post(&s->action_ready_sem);

    if (req->action == ACT_QUIT) return;

    if (sem_wait_retry_until_running(&s->action_done_sem, s) < 0) return;

    pthread_mutex_lock(&s->action_mutex);
    if (s->pending_action.status == REQ_DONE)
        s->pending_action.status = REQ_EMPTY;
    pthread_mutex_unlock(&s->action_mutex);
}

#endif
