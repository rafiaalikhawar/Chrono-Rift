#ifndef ARTIFACT_H
#define ARTIFACT_H
#include "shared.h"
#include "shared_helpers.h"

static const char* ARTIFACT_NAMES[ARTIFACT_COUNT] = {
    "Solar Core", "Lunar Blade", "Eclipse Relic"
};

static inline int artifact_slot_cost(int art_id) {
    if (art_id == ART_SOLAR || art_id == ART_LUNAR) return 10;
    if (art_id == ART_ECLIPSE) return INVENTORY_SLOTS;
    return 0;
}

static inline int artifact_slots_used(SharedState* s, int kind, int ent_id) {
    Entity* ent = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];
    int used = 0;
    for (int a = 0; a < ARTIFACT_COUNT; a++) {
        if (ent->holds_artifact[a]) used += artifact_slot_cost(a);
    }
    return used;
}

static inline int artifact_has_capacity(SharedState* s, int kind, int ent_id, int art_id) {
    Entity* ent = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];
    if (ent->holds_artifact[art_id]) return 1;
    return artifact_slots_used(s, kind, ent_id) + artifact_slot_cost(art_id) <= INVENTORY_SLOTS;
}

// Non-blocking acquire: succeeds only if the artifact is active and free.
static inline int artifact_try_acquire(SharedState* s, int kind, int ent_id, int art_id) {
    pthread_mutex_lock(&s->artifact_mutex);
    int ok = 0;
    // The check and assignment happen under one mutex, so only one holder wins.
    if (s->artifact_active[art_id] &&
        s->artifact_holder[art_id] == -1 &&
        artifact_has_capacity(s, kind, ent_id, art_id)) {
        s->artifact_holder[art_id] = ent_id;
        s->artifact_holder_kind[art_id] = kind;
        s->artifact_ever_held[art_id] = 1;          // used to unlock Eclipse later
        if (kind == ENT_PLAYER) s->players[ent_id].holds_artifact[art_id] = 1;
        else                    s->enemies[ent_id].holds_artifact[art_id] = 1;
        ok = 1;
    }
    pthread_mutex_unlock(&s->artifact_mutex);
    return ok;
}



// Wait briefly for an artifact. Timeout keeps a thread from waiting forever.
static inline int artifact_acquire(SharedState* s, int kind, int ent_id, int art_id) {
    char buf[LOG_MSG_LEN];
    Entity* me = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];

    pthread_mutex_lock(&s->artifact_mutex);
    if (kind == ENT_PLAYER) s->player_wants[ent_id] = art_id;
    else                    s->enemy_wants[ent_id]  = art_id;
    pthread_mutex_unlock(&s->artifact_mutex);

    int tries = 0;
    while (tries < 100) {  // 100 * 50ms = 5 seconds max
        if (artifact_try_acquire(s, kind, ent_id, art_id)) {
            pthread_mutex_lock(&s->artifact_mutex);
            if (kind == ENT_PLAYER) s->player_wants[ent_id] = -1;
            else                    s->enemy_wants[ent_id]  = -1;
            pthread_mutex_unlock(&s->artifact_mutex);

            snprintf(buf, LOG_MSG_LEN, "%s acquired %s",
                     me->name, ARTIFACT_NAMES[art_id]);
            log_push(s, buf);
            return 1;
        }
        usleep(50000);
        tries++;
    }
    // Timed out, so clear the wait request.
    pthread_mutex_lock(&s->artifact_mutex);
    if (kind == ENT_PLAYER) s->player_wants[ent_id] = -1;
    else                    s->enemy_wants[ent_id]  = -1;
    pthread_mutex_unlock(&s->artifact_mutex);
    return 0;
}

// Release one artifact if this entity is the current holder.
static inline void artifact_release(SharedState* s, int kind, int ent_id, int art_id) {
    char buf[LOG_MSG_LEN];
    Entity* me = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];

    pthread_mutex_lock(&s->artifact_mutex);
    if (s->artifact_holder[art_id] == ent_id && s->artifact_holder_kind[art_id] == kind) {
        s->artifact_holder[art_id] = -1;
        s->artifact_holder_kind[art_id] = -1;
        if (kind == ENT_PLAYER) s->players[ent_id].holds_artifact[art_id] = 0;
        else                    s->enemies[ent_id].holds_artifact[art_id] = 0;

        snprintf(buf, LOG_MSG_LEN, "%s released %s",
                 me->name, ARTIFACT_NAMES[art_id]);
        log_push(s, buf);
    }
    pthread_mutex_unlock(&s->artifact_mutex);
}

// Release every artifact an entity holds. Used by the deadlock resolver.
static inline void artifact_release_all(SharedState* s, int kind, int ent_id) {
    for (int i = 0; i < ARTIFACT_COUNT; i++) {
        if (s->artifact_holder[i] == ent_id && s->artifact_holder_kind[i] == kind) {
            artifact_release(s, kind, ent_id, i);
        }
    }
}

#endif


