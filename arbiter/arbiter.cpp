#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>

#include "shared.h"
#include "shared_helpers.h"
#include "inventory.h"
#include "artifact.h"


static SharedState* shm  = NULL;
static pid_t  hip_pid = -1;
static pid_t  hip_pids[MAX_HUMAN_PROCS] = {-1, -1};
static int    hip_process_count = 1;
static pid_t  asp_pid = -1;

static int arbiter_artifact_has_capacity(SharedState* s, int kind, int ent_id, int art_id);
static void clear_waiters_for_free_artifacts(SharedState* s);
static int player_inventory_contains_item(SharedState* s, int player_id, int item_id);
static int player_inventory_used_slots(SharedState* s, int player_id);
static int owner_hip_for_player(SharedState* s, int player_id);
static int same_human_side(SharedState* s, int p1, int p2);
static int alive_players_for_hip(SharedState* s, int hip_id);
static void check_pvp_winner(SharedState* s);
static const int TICK_POLL_USEC    = 1000000;
static const int COMBAT_TICK_USEC  = TICK_POLL_USEC;
static const double COMBAT_TICK_SECONDS =
    (double)COMBAT_TICK_USEC / 1000000.0;

/*
   SIGALRM is used for two timed OS behaviours:
   enemy-turn timeout, and resuming ASP after Ultimate.
   For the timeout case, the handler only sets a flag; the main loop changes shm.
*/
static volatile sig_atomic_t g_npc_timeout_armed = 0;
static volatile sig_atomic_t g_npc_timeout_fired = 0;
static volatile sig_atomic_t g_ultimate_asp_pid  = -1;
static volatile sig_atomic_t g_shutdown_requested = 0;

static void install_sigalrm_handler(void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = handler;
    sa.sa_flags   = 0;
    sigaction(SIGALRM, &sa, NULL);
}

static void on_npc_timeout_alarm(int sig) {
    (void) sig;
    g_npc_timeout_armed = 0;
    g_npc_timeout_fired = 1;
}

static void on_ultimate_resume_alarm(int sig) {
    (void) sig;
    pid_t pid = (pid_t) g_ultimate_asp_pid;
    if (pid > 0) {
        kill(pid, SIGCONT);
        write(STDOUT_FILENO,
              "[ULTIMATE] SIGALRM handler sent SIGCONT to ASP\n",
              sizeof("[ULTIMATE] SIGALRM handler sent SIGCONT to ASP\n") - 1);
    }
    g_ultimate_asp_pid = -1;
}

static void alarm_arm_npc_timeout(unsigned seconds) {
    if (g_ultimate_asp_pid > 0) return;
    g_npc_timeout_armed = 1;
    g_npc_timeout_fired = 0;
    install_sigalrm_handler(on_npc_timeout_alarm);
    alarm(seconds);
}

static void alarm_arm_ultimate_resume(pid_t target_pid, unsigned seconds) {
    g_npc_timeout_armed = 0;
    g_npc_timeout_fired = 0;
    g_ultimate_asp_pid = (sig_atomic_t) target_pid;
    install_sigalrm_handler(on_ultimate_resume_alarm);
    alarm(seconds);
}

static void alarm_disarm(void) {
    alarm(0);
    g_npc_timeout_armed = 0;
    g_npc_timeout_fired = 0;
    g_ultimate_asp_pid = -1;
}

static int signal_thread_or_process(pid_t process_pid, pid_t thread_tid, int sig) {
    if (process_pid <= 0) return -1;
#ifdef SYS_tgkill
    if (thread_tid > 0) {
        if (syscall(SYS_tgkill, process_pid, thread_tid, sig) == 0)
            return 0;
    }
#endif
    return kill(process_pid, sig);
}

/* Make a pthread mutex usable by all processes attached to shared memory. */
static void init_mutex_shared(pthread_mutex_t* m) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void destroy_shared_sync(SharedState* s) {
    if (!s) return;
    for (int i = 0; i < MAX_PLAYERS; i++) sem_destroy(&s->player_turn_sem[i]);
    for (int i = 0; i < MAX_ENEMIES; i++) sem_destroy(&s->enemy_turn_sem[i]);
    sem_destroy(&s->action_ready_sem);
    sem_destroy(&s->action_done_sem);

    pthread_mutex_destroy(&s->inv_mutex);
    pthread_mutex_destroy(&s->artifact_mutex);
    pthread_mutex_destroy(&s->log_mutex);
    pthread_mutex_destroy(&s->state_mutex);
    pthread_mutex_destroy(&s->drops_mutex);
    pthread_mutex_destroy(&s->action_mutex);
}

static int rand_between(int lo, int hi) {
    return lo + rand() % (hi - lo + 1);
}

#ifndef RUNTIME_ENEMY_COUNT
#define RUNTIME_ENEMY_COUNT 1
#endif

static unsigned int enemy_count_seed_value(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((unsigned int)ROLL_SEED) ^
           ((unsigned int)ts.tv_sec) ^
           ((unsigned int)ts.tv_nsec) ^
           ((unsigned int)getpid());
}

static int roll_player_hp_value(void) {
    return ROLL_LAST_THREE + rand_between(100, 1000);
}

static int roll_enemy_hp_value(void) {
    return ROLL_LAST_TWO + rand_between(50, 200);
}

static void log_balance_settings(SharedState* s) {
    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "ROLL_SEED: %d", ROLL_SEED);
    log_push(s, buf);
    snprintf(buf, LOG_MSG_LEN, "Balance mode: %s", roll_balance_mode());
    log_push(s, buf);
    log_push(s, "Player HP formula: 722 + random(100..1000)");
    log_push(s, "Enemy HP formula: 22 + random(50..200)");
    log_push(s, "Player damage formula: 2+10");
    log_push(s, "Enemy damage formula: 2+10");
}

static void log_enemy_lifecycle_settings(SharedState* s) {
    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "Enemies spawned this run: %d", s->active_enemies);
    log_push(s, buf);
    snprintf(buf, LOG_MSG_LEN, "Initial enemies spawned: %d/10",
             s->initial_enemies_spawned);
    log_push(s, buf);
    snprintf(buf, LOG_MSG_LEN, "Total enemies spawned: %d/10",
             s->total_enemies_spawned);
    log_push(s, buf);
    log_push(s, "Enemy count seed: ROLL_SEED mixed with runtime entropy");
    log_push(s, "Randomized using ROLL_SEED: 240722 plus time/pid");
}

static void setup_players(SharedState* s, int n) {
    s->active_players = n;
    srand(ROLL_SEED);
    int player_speed = 100 / n;

    for (int i = 0; i < MAX_PLAYERS; i++) {
        Entity* p = &s->players[i];
        p->id = i;
        p->kind = ENT_PLAYER;
        snprintf(p->name, NAME_LEN, "Player%d", i + 1);

        int hp = roll_player_hp_value();
        p->hp_max = hp;
        p->hp = (i < n) ? hp : 0;

        p->damage = roll_player_base_damage();
        p->speed = player_speed;
        p->last_acted_tick = 0;
        p->stamina_max = STAMINA_MAX_PLAYER;
        p->stamina = 0;
        p->stamina_fraction = 0.0;
        p->alive = (i < n) ? 1 : 0;
        p->stunned_ticks = 0;
        p->stunned_until_ms = -1;
        p->weapon_item_id = -1;
        for (int a = 0; a < ARTIFACT_COUNT; a++)
            p->holds_artifact[a] = 0;
    }
}

static void setup_enemies(SharedState* s) {
    srand(enemy_count_seed_value());
    int n = 2 + rand() % 8;
    s->active_enemies = n;
    s->initial_enemies_spawned = n;
    s->total_enemies_spawned = n;

    srand(ROLL_SEED);
    for (int i = 0; i < MAX_ENEMIES; i++) {
        Entity* e = &s->enemies[i];
        e->id = i;
        e->kind = ENT_ENEMY;
        snprintf(e->name, NAME_LEN, "Enemy%d", i + 1);

        int hp = roll_enemy_hp_value();
        e->hp_max = hp;
        e->hp = (i < n) ? hp : 0;

        e->damage = roll_enemy_base_damage();
        e->speed = 10 + rand() % 21;
        e->last_acted_tick = 0;
        e->stamina_max = STAMINA_MAX_ENEMY;
        e->stamina = 0;
        e->stamina_fraction = 0.0;
        e->alive = (i < n) ? 1 : 0;
        e->stunned_ticks = 0;
         e->stunned_until_ms = -1;
        e->weapon_item_id = -1;

        for (int a = 0; a < ARTIFACT_COUNT; a++) e->holds_artifact[a] = 0;
    }
}

static void clear_inventory(SharedState* s) {
    for (int p = 0; p < MAX_PLAYERS; p++) {
        for (int k = 0; k < INVENTORY_SLOTS; k++) {
            s->inventory[p][k].occupied = 0;
            s->inventory[p][k].item_id = -1;
            s->inventory[p][k].owner_id = p;
            s->inventory[p][k].span_start = -1;
            s->inventory[p][k].span_size = 0;
        }
        for (int k = 0; k < STORAGE_SLOTS; k++) {
            s->storage[p][k].occupied = 0;
            s->storage[p][k].item_id = -1;
            s->storage[p][k].owner_id = p;
            s->storage[p][k].span_start = -1;
            s->storage[p][k].span_size = 0;
        }
    }
}

static void clear_artifacts(SharedState* s) {
    for (int i = 0; i < ARTIFACT_COUNT; i++) {
        s->artifact_holder[i] = -1;
        s->artifact_holder_kind[i] = -1;
        s->artifact_ever_held[i] = 0;
    }
    s->artifact_active[ART_SOLAR]   = 1;
    s->artifact_active[ART_LUNAR]   = 1;
    s->artifact_active[ART_ECLIPSE] = 0;

    for (int i = 0; i < MAX_PLAYERS; i++) s->player_wants[i] = -1;
    for (int i = 0; i < MAX_ENEMIES; i++) s->enemy_wants[i]  = -1;
    s->deadlocks_detected = 0;
    s->deadlocks_resolved = 0;
}

static void clear_log(SharedState* s) {
    s->log.head  = 0;
    s->log.count = 0;
    s->log.total_written = 0;
    for (int i = 0; i < LOG_SLOTS; i++) s->log.msgs[i][0] = '\0';
}

static void respawn_enemy(SharedState* s, int idx) {
    Entity* e = &s->enemies[idx];
    int next_enemy_number = s->total_enemies_spawned + 1;
    int hp = roll_enemy_hp_value();
    snprintf(e->name, NAME_LEN, "Enemy%d", next_enemy_number);
    e->hp_max = hp;
    e->hp = hp;
    e->damage = roll_enemy_base_damage();
    e->speed = 10 + rand() % 21;
    e->stamina_max = STAMINA_MAX_ENEMY;
    e->stamina = 0;
    e->stamina_fraction = 0.0;
    e->alive = 1;
    e->stunned_ticks = 0;
    e->stunned_until_ms = -1;
    e->weapon_item_id = -1;
    for (int a = 0; a < ARTIFACT_COUNT; a++) e->holds_artifact[a] = 0;
    pthread_mutex_lock(&s->artifact_mutex);
    s->enemy_wants[idx] = -1;
    pthread_mutex_unlock(&s->artifact_mutex);
    s->total_enemies_spawned++;

    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "%s spawned in freed slot with HP %d/%d",
             e->name, e->hp, e->hp_max);
    log_push(s, buf);
    snprintf(buf, LOG_MSG_LEN, "Total enemies spawned: %d/10",
             s->total_enemies_spawned);
    log_push(s, buf);
}

static void retire_enemy_slot(Entity* e) {
    e->hp = 0;
    e->hp_max = 0;
    e->stamina = 0;
    e->stamina_fraction = 0.0;
    e->stamina_max = 0;
    e->damage = 0;
    e->speed = 0;
    e->stunned_ticks = 0;
    e->stunned_until_ms = -1;
    e->weapon_item_id = -1;
}

static void try_drop_weapon(SharedState* s, ActionRequest* req, Entity* defeated) {
    if (defeated && defeated->weapon_item_id >= 0) {
        char buf[LOG_MSG_LEN];
        const ItemDef* held = find_item(defeated->weapon_item_id);
        snprintf(buf, LOG_MSG_LEN, "%s held %s, so no weapon dropped",
                 defeated->name, held ? held->name : "a weapon");
        log_push(s, buf);
        return;
    }
    if ((rand() % 100) >= DROP_PROBABILITY) return;

    static const int drop_cycle[] = { 7, 6, 5, 4, 3, 8 };
    int item_id = drop_cycle[s->enemies_killed % 6];

    pthread_mutex_lock(&s->drops_mutex);
    for (int i = 0; i < MAX_DROPS; i++) {
        if (!s->drops[i].active) {
            s->drops[i].active = 1;
            s->drops[i].item_id = item_id;
            s->drops[i].killed_by_id = req->submitter_id;
            s->drops[i].killed_by_kind = req->submitter_kind;
            s->drops[i].ticks_remaining = 12;

            const ItemDef* def = find_item(item_id);
            char buf[LOG_MSG_LEN];
            snprintf(buf, LOG_MSG_LEN, "Drop appeared: %s",
                     def ? def->name : "weapon");
            log_push(s, buf);
            break;
        }
    }
    pthread_mutex_unlock(&s->drops_mutex);
}

static void log_inventory_insert(SharedState* s, const char* who,
                                 int item_id, int start) {
    const ItemDef* def = find_item(item_id);
    if (!def || start < 0) return;
    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "%s inserted %s at slots %d-%d",
             who, def->name, start, start + def->slots - 1);
    log_push(s, buf);
}

static int is_artifact_inventory_item(int item_id) {
    return item_id == 1 || item_id == 2 || item_id == 9;
}

static int artifact_inventory_start(int art) {
    if (art == ART_SOLAR) return 0;
    if (art == ART_LUNAR) return 10;
    if (art == ART_ECLIPSE) return 0;
    return -1;
}

static void clear_slots(InvSlot* slots, int owner_id, int start, int size) {
    for (int k = 0; k < size; k++) {
        int idx = start + k;
        slots[idx].occupied = 0;
        slots[idx].item_id = -1;
        slots[idx].owner_id = owner_id;
        slots[idx].span_start = -1;
        slots[idx].span_size = 0;
    }
}

static int purge_item_from_slots(InvSlot* slots, int slot_count,
                                 int owner_id, int item_id) {
    int removed = 0;
    for (int k = 0; k < slot_count; k++) {
        if (!slots[k].occupied) continue;
        if (slots[k].item_id != item_id) continue;
        if (slots[k].span_start != k) continue;
        int start = slots[k].span_start;
        int size = slots[k].span_size;
        clear_slots(slots, owner_id, start, size);
        removed++;
    }
    return removed;
}

static int purge_item_from_storage(SharedState* s, int player_id, int item_id) {
    int removed;
    pthread_mutex_lock(&s->inv_mutex);
    removed = purge_item_from_slots(s->storage[player_id], STORAGE_SLOTS,
                                    player_id, item_id);
    pthread_mutex_unlock(&s->inv_mutex);
    return removed;
}

static int storage_take_item(SharedState* s, int player_id, int slot,
                             int* item_id_out, int* start_out, int* size_out) {
    int ok = 0;
    pthread_mutex_lock(&s->inv_mutex);
    if (slot >= 0 && slot < STORAGE_SLOTS &&
        s->storage[player_id][slot].occupied) {
        InvSlot* sl = &s->storage[player_id][slot];
        int start = sl->span_start;
        int size = sl->span_size;
        if (start >= 0 && size > 0 && start + size <= STORAGE_SLOTS) {
            if (item_id_out) *item_id_out = sl->item_id;
            if (start_out) *start_out = start;
            if (size_out) *size_out = size;
            clear_slots(s->storage[player_id], player_id, start, size);
            ok = 1;
        }
    }
    pthread_mutex_unlock(&s->inv_mutex);
    return ok;
}

static int storage_restore_item(SharedState* s, int player_id, int item_id,
                                int start, int size) {
    int ok = 0;
    pthread_mutex_lock(&s->inv_mutex);
    if (start >= 0 && size > 0 && start + size <= STORAGE_SLOTS) {
        ok = 1;
        for (int k = 0; k < size; k++) {
            if (s->storage[player_id][start + k].occupied) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            for (int k = 0; k < size; k++) {
                int idx = start + k;
                s->storage[player_id][idx].occupied = 1;
                s->storage[player_id][idx].item_id = item_id;
                s->storage[player_id][idx].owner_id = player_id;
                s->storage[player_id][idx].span_start = start;
                s->storage[player_id][idx].span_size = size;
            }
        }
    }
    pthread_mutex_unlock(&s->inv_mutex);
    return ok;
}

static int purge_item_from_inventory(SharedState* s, int player_id,
                                     int item_id, int* start_out,
                                     int* size_out) {
    int removed = 0;
    int first_start = -1, first_size = 0;
    pthread_mutex_lock(&s->inv_mutex);
    for (int k = 0; k < INVENTORY_SLOTS; k++) {
        InvSlot* sl = &s->inventory[player_id][k];
        if (!sl->occupied || sl->item_id != item_id || sl->span_start != k)
            continue;
        if (first_start < 0) {
            first_start = sl->span_start;
            first_size = sl->span_size;
        }
        clear_slots(s->inventory[player_id], player_id,
                    sl->span_start, sl->span_size);
        removed++;
    }
    pthread_mutex_unlock(&s->inv_mutex);
    if (start_out) *start_out = first_start;
    if (size_out) *size_out = first_size;
    return removed;
}

struct SwapCandidate {
    int slot;
    int item_id;
    int start;
    int size;
};

static int free_array_has_run(const int* free_slots, int count, int needed) {
    int run = 0;
    for (int i = 0; i < count; i++) {
        if (free_slots[i]) {
            run++;
            if (run >= needed) return 1;
        } else {
            run = 0;
        }
    }
    return 0;
}

static int inventory_has_run_after_removal(const int* inv_free,
                                           const SwapCandidate* candidates,
                                           int candidate_count,
                                           unsigned mask,
                                           int needed) {
    int sim[INVENTORY_SLOTS];
    for (int i = 0; i < INVENTORY_SLOTS; i++) sim[i] = inv_free[i];

    for (int i = 0; i < candidate_count; i++) {
        if (!(mask & (1u << i))) continue;
        for (int k = 0; k < candidates[i].size; k++)
            sim[candidates[i].start + k] = 1;
    }
    return free_array_has_run(sim, INVENTORY_SLOTS, needed);
}

static int storage_can_accept_removed_items(const int* storage_free,
                                            const SwapCandidate* candidates,
                                            int candidate_count,
                                            unsigned mask) {
    int sim[STORAGE_SLOTS];
    for (int i = 0; i < STORAGE_SLOTS; i++) sim[i] = storage_free[i];

    for (int i = 0; i < candidate_count; i++) {
        if (!(mask & (1u << i))) continue;
        int run = 0, start = -1;
        for (int k = 0; k < STORAGE_SLOTS; k++) {
            if (sim[k]) {
                run++;
                if (run >= candidates[i].size) {
                    start = k - candidates[i].size + 1;
                    break;
                }
            } else {
                run = 0;
            }
        }
        if (start < 0) return 0;
        for (int k = 0; k < candidates[i].size; k++)
            sim[start + k] = 0;
    }
    return 1;
}

static int make_inventory_space_for(SharedState* s, int player_id,
                                    int item_id, const char* who) {
    const ItemDef* def = find_item(item_id);
    if (!def) return -1;

    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "No contiguous %d-slot space for %s",
             def->slots, def->name);
    log_push(s, buf);

    int inv_free[INVENTORY_SLOTS];
    int storage_free[STORAGE_SLOTS];
    SwapCandidate candidates[INVENTORY_SLOTS];
    int candidate_count = 0;

    pthread_mutex_lock(&s->inv_mutex);
    for (int k = 0; k < INVENTORY_SLOTS; k++) {
        const InvSlot* sl = &s->inventory[player_id][k];
        inv_free[k] = !sl->occupied;
        if (sl->occupied && sl->span_start == k &&
            !is_artifact_inventory_item(sl->item_id)) {
            candidates[candidate_count++] = { k, sl->item_id,
                                              sl->span_start, sl->span_size };
        }
    }
    for (int k = 0; k < STORAGE_SLOTS; k++)
        storage_free[k] = !s->storage[player_id][k].occupied;
    pthread_mutex_unlock(&s->inv_mutex);

    unsigned best_mask = 0;
    int best_items = INVENTORY_SLOTS + 1;
    int best_slots = INVENTORY_SLOTS + 1;
    unsigned limit = (candidate_count >= 31) ? 0 : (1u << candidate_count);

    for (unsigned mask = 1; mask < limit; mask++) {
        if (!inventory_has_run_after_removal(inv_free, candidates,
                                             candidate_count, mask,
                                             def->slots))
            continue;
        if (!storage_can_accept_removed_items(storage_free, candidates,
                                              candidate_count, mask))
            continue;

        int removed_items = 0;
        int removed_slots = 0;
        for (int i = 0; i < candidate_count; i++) {
            if (!(mask & (1u << i))) continue;
            removed_items++;
            removed_slots += candidates[i].size;
        }
        if (removed_items < best_items ||
            (removed_items == best_items && removed_slots < best_slots)) {
            best_mask = mask;
            best_items = removed_items;
            best_slots = removed_slots;
        }
    }

    if (!best_mask) {
        snprintf(buf, LOG_MSG_LEN, "%s: no minimal swap set fits storage",
                 who);
        log_push(s, buf);
        return -1;
    }

    for (int i = 0; i < candidate_count; i++) {
        if (!(best_mask & (1u << i))) continue;
        const ItemDef* old_def = find_item(candidates[i].item_id);
        if (inv_swap_out(s, player_id, candidates[i].slot) < 0) {
            snprintf(buf, LOG_MSG_LEN, "%s: storage full, cannot swap out %s",
                     who, old_def ? old_def->name : "item");
            log_push(s, buf);
            return -1;
        }

        snprintf(buf, LOG_MSG_LEN, "%s swapped out %s slots %d-%d to storage",
                 who, old_def ? old_def->name : "item",
                 candidates[i].start, candidates[i].start + candidates[i].size - 1);
        log_push(s, buf);
    }

    int placed = inv_add(s, player_id, item_id);
    if (placed < 0) {
        snprintf(buf, LOG_MSG_LEN, "%s: minimal swaps completed but placement failed",
                 who);
        log_push(s, buf);
    }
    return placed;
}

static int add_item_with_swap(SharedState* s, int player_id,
                              int item_id, const char* who) {
    int placed = inv_add(s, player_id, item_id);
    if (placed < 0)
        placed = make_inventory_space_for(s, player_id, item_id, who);
    if (placed >= 0)
        log_inventory_insert(s, who, item_id, placed);
    return placed;
}

static int artifact_inventory_item_id(int art) {
    if (art == ART_SOLAR) return 1;
    if (art == ART_LUNAR) return 2;
    if (art == ART_ECLIPSE) return 9;
    return -1;
}

static int find_conflict_in_span(SharedState* s, int player_id,
                                 int start, int size, int* slot_out,
                                 int* item_out, int* span_start_out,
                                 int* span_size_out) {
    int found = 0;
    pthread_mutex_lock(&s->inv_mutex);
    for (int k = start; k < start + size; k++) {
        InvSlot* sl = &s->inventory[player_id][k];
        if (!sl->occupied) continue;
        if (is_artifact_inventory_item(sl->item_id)) continue;
        if (slot_out) *slot_out = sl->span_start;
        if (item_out) *item_out = sl->item_id;
        if (span_start_out) *span_start_out = sl->span_start;
        if (span_size_out) *span_size_out = sl->span_size;
        found = 1;
        break;
    }
    pthread_mutex_unlock(&s->inv_mutex);
    return found;
}

static int ensure_span_free_for_artifact(SharedState* s, int player_id,
                                         int start, int size,
                                         const char* who,
                                         const char* artifact_name) {
    char buf[LOG_MSG_LEN];
    for (int guard = 0; guard < INVENTORY_SLOTS; guard++) {
        int slot = -1, item_id = -1, old_start = -1, old_size = 0;
        if (!find_conflict_in_span(s, player_id, start, size,
                                   &slot, &item_id, &old_start, &old_size))
            return 1;

        const ItemDef* old_def = find_item(item_id);
        if (is_artifact_inventory_item(item_id)) {
            snprintf(buf, LOG_MSG_LEN,
                     "%s: cannot move %s while placing %s",
                     who, old_def ? old_def->name : "artifact",
                     artifact_name);
            log_push(s, buf);
            return 0;
        }

        if (inv_swap_out(s, player_id, slot) < 0) {
            snprintf(buf, LOG_MSG_LEN,
                     "%s: storage full, cannot swap out %s",
                     who, old_def ? old_def->name : "item");
            log_push(s, buf);
            return 0;
        }

        snprintf(buf, LOG_MSG_LEN, "%s swapped out %s slots %d-%d to storage",
                 who, old_def ? old_def->name : "item",
                 old_start, old_start + old_size - 1);
        log_push(s, buf);
    }
    return 0;
}

static int place_artifact_item_exact(SharedState* s, int player_id,
                                     int item_id, int start,
                                     const char* who) {
    const ItemDef* def = find_item(item_id);
    if (!def) return -1;

    int placed = -1;
    pthread_mutex_lock(&s->inv_mutex);
    int free_span = 1;
    for (int k = 0; k < def->slots; k++) {
        if (s->inventory[player_id][start + k].occupied) {
            free_span = 0;
            break;
        }
    }
    if (free_span) {
        for (int k = 0; k < def->slots; k++) {
            int idx = start + k;
            s->inventory[player_id][idx].occupied = 1;
            s->inventory[player_id][idx].item_id = item_id;
            s->inventory[player_id][idx].owner_id = player_id;
            s->inventory[player_id][idx].span_start = start;
            s->inventory[player_id][idx].span_size = def->slots;
        }
        placed = start;
    }
    pthread_mutex_unlock(&s->inv_mutex);

    if (placed >= 0)
        log_inventory_insert(s, who, item_id, placed);
    return placed;
}

static int sync_player_artifact_inventory_layout(SharedState* s, int player_id) {
    int held[ARTIFACT_COUNT];
    for (int a = 0; a < ARTIFACT_COUNT; a++)
        held[a] = s->players[player_id].holds_artifact[a];

    purge_item_from_storage(s, player_id, 1);
    purge_item_from_storage(s, player_id, 2);
    purge_item_from_storage(s, player_id, 9);

    if (!held[ART_SOLAR])
        purge_item_from_inventory(s, player_id, 1, NULL, NULL);
    if (!held[ART_LUNAR])
        purge_item_from_inventory(s, player_id, 2, NULL, NULL);
    if (!held[ART_ECLIPSE])
        purge_item_from_inventory(s, player_id, 9, NULL, NULL);

    if (held[ART_ECLIPSE]) {
        int item_id = artifact_inventory_item_id(ART_ECLIPSE);
        int start = artifact_inventory_start(ART_ECLIPSE);
        const ItemDef* def = find_item(item_id);
        if (!def || start < 0) return 0;

        if (player_inventory_contains_item(s, player_id, item_id))
            return 1;

        if (!ensure_span_free_for_artifact(s, player_id, start, def->slots,
                                           s->players[player_id].name,
                                           ARTIFACT_NAMES[ART_ECLIPSE]))
            return 0;

        if (place_artifact_item_exact(s, player_id, item_id, start,
                                      s->players[player_id].name) < 0)
            return 0;

        char buf[LOG_MSG_LEN];
        snprintf(buf, LOG_MSG_LEN,
                 "%s inventory full: Eclipse Relic occupies 20/20 slots",
                 s->players[player_id].name);
        log_push(s, buf);
        return 1;
    }

    int primary_artifacts = held[ART_SOLAR] + held[ART_LUNAR];
    if (primary_artifacts <= 1) {
        int art = held[ART_SOLAR] ? ART_SOLAR : ART_LUNAR;
        if (!held[art]) return 1;

        int item_id = artifact_inventory_item_id(art);
        if (player_inventory_contains_item(s, player_id, item_id))
            return 1;

        int placed = add_item_with_swap(s, player_id, item_id,
                                        s->players[player_id].name);
        return placed >= 0;
    }

    for (int art = 0; art < 2; art++) {
        if (!held[art]) continue;
        int item_id = artifact_inventory_item_id(art);
        int start = artifact_inventory_start(art);
        const ItemDef* def = find_item(item_id);
        if (!def || start < 0) return 0;

        if (!ensure_span_free_for_artifact(s, player_id, start, def->slots,
                                           s->players[player_id].name,
                                           ARTIFACT_NAMES[art]))
            return 0;
    }

    purge_item_from_inventory(s, player_id, 1, NULL, NULL);
    purge_item_from_inventory(s, player_id, 2, NULL, NULL);

    for (int art = 0; art < 2; art++) {
        if (!held[art]) continue;
        int item_id = artifact_inventory_item_id(art);
        int start = artifact_inventory_start(art);
        if (place_artifact_item_exact(s, player_id, item_id, start,
                                      s->players[player_id].name) < 0)
            return 0;
    }

    if (held[ART_SOLAR] && held[ART_LUNAR] &&
        player_inventory_used_slots(s, player_id) == INVENTORY_SLOTS) {
        char buf[LOG_MSG_LEN];
        snprintf(buf, LOG_MSG_LEN,
                 "%s inventory full: Solar + Lunar occupy 20/20 slots",
                 s->players[player_id].name);
        log_push(s, buf);
    }
    return 1;
}

static int player_inventory_contains_item(SharedState* s, int player_id, int item_id) {
    int found = 0;
    pthread_mutex_lock(&s->inv_mutex);
    for (int k = 0; k < INVENTORY_SLOTS; k++) {
        if (s->inventory[player_id][k].occupied &&
            s->inventory[player_id][k].item_id == item_id) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s->inv_mutex);
    return found;
}

static int player_inventory_used_slots(SharedState* s, int player_id) {
    int used = 0;
    pthread_mutex_lock(&s->inv_mutex);
    for (int k = 0; k < INVENTORY_SLOTS; k++)
        if (s->inventory[player_id][k].occupied) used++;
    pthread_mutex_unlock(&s->inv_mutex);
    return used;
}

static int sync_artifact_inventory_on_acquire(SharedState* s, int kind, int ent_id, int art) {
    if (kind != ENT_PLAYER) return 1;
    int item_id = artifact_inventory_item_id(art);
    if (item_id < 0) return 1;

    if (!sync_player_artifact_inventory_layout(s, ent_id)) {
        char buf[LOG_MSG_LEN];
        snprintf(buf, LOG_MSG_LEN, "%s could not place %s in active inventory",
                 s->players[ent_id].name, ARTIFACT_NAMES[art]);
        log_push(s, buf);
        return 0;
    }
    return 1;
}

static void free_artifact_inventory_item(SharedState* s, int player_id, int art) {
    int item_id = artifact_inventory_item_id(art);
    if (item_id < 0) return;

    int start = -1, size = 0;
    purge_item_from_inventory(s, player_id, item_id, &start, &size);
    int storage_removed = purge_item_from_storage(s, player_id, item_id);

    if (start >= 0) {
        char buf[LOG_MSG_LEN];
        snprintf(buf, LOG_MSG_LEN, "%s freed inventory slots %d-%d from %s",
                 s->players[player_id].name, start, start + size - 1,
                 ARTIFACT_NAMES[art]);
        log_push(s, buf);
    }
    if (storage_removed > 0) {
        char buf[LOG_MSG_LEN];
        snprintf(buf, LOG_MSG_LEN, "%s removed stale %s copy from storage",
                 s->players[player_id].name, ARTIFACT_NAMES[art]);
        log_push(s, buf);
    }
}

static void arbiter_release_artifact(SharedState* s, int kind, int ent_id, int art) {
    artifact_release(s, kind, ent_id, art);
    if (kind == ENT_PLAYER) free_artifact_inventory_item(s, ent_id, art);
}

static void log_hp_change(SharedState* s, const char* name, int old_hp, int new_hp) {
    char buf[LOG_MSG_LEN];
    snprintf(buf, LOG_MSG_LEN, "%s HP %d -> %d", name, old_hp, new_hp);
    log_push(s, buf);
}

static void mark_drops_ignored_by_player(SharedState* s, const char* player_name) {
    char buf[LOG_MSG_LEN];
    pthread_mutex_lock(&s->drops_mutex);
    for (int d = 0; d < MAX_DROPS; d++) {
        if (!s->drops[d].active) continue;
        const ItemDef* def = find_item(s->drops[d].item_id);
        snprintf(buf, LOG_MSG_LEN, "%s ignored drop %s",
                 player_name, def ? def->name : "weapon");
        log_push(s, buf);
        if (s->drops[d].ticks_remaining > 1)
            s->drops[d].ticks_remaining = 1;
    }
    pthread_mutex_unlock(&s->drops_mutex);
}

static int enemy_claim_drop_locked(SharedState* s, int dslot, char* buf) {
    int alive_ids[MAX_ENEMIES], alive_n = 0;
    for (int i = 0; i < s->active_enemies; i++) {
        if (s->enemies[i].alive) alive_ids[alive_n++] = i;
    }
    const ItemDef* def = find_item(s->drops[dslot].item_id);
    if (alive_n <= 0) {
        snprintf(buf, LOG_MSG_LEN, "Drop %s vanished: no enemy alive",
                 def ? def->name : "weapon");
        s->drops[dslot].active = 0;
        return 0;
    }

    int eid = alive_ids[rand() % alive_n];
    if (def) s->enemies[eid].weapon_item_id = def->id;
    if (def && s->enemies[eid].damage < def->dmg_bonus)
        s->enemies[eid].damage = def->dmg_bonus;
    snprintf(buf, LOG_MSG_LEN, "%s picked up %s, damage now %d",
             s->enemies[eid].name, def ? def->name : "weapon",
             s->enemies[eid].damage);
    s->drops[dslot].active = 0;
    return 1;
}

static void release_resources_on_death(SharedState* s, Entity* ent) {
    char buf[LOG_MSG_LEN];
    for (int a = 0; a < ARTIFACT_COUNT; a++) {
        if (!ent->holds_artifact[a]) continue;
        snprintf(buf, LOG_MSG_LEN, "%s died and released %s",
                 ent->name, ARTIFACT_NAMES[a]);
        log_push(s, buf);
        arbiter_release_artifact(s, ent->kind, ent->id, a);
    }

    pthread_mutex_lock(&s->artifact_mutex);
    int had_wait = 0;
    if (ent->kind == ENT_PLAYER && s->player_wants[ent->id] != -1) {
        s->player_wants[ent->id] = -1;
        had_wait = 1;
    } else if (ent->kind == ENT_ENEMY && s->enemy_wants[ent->id] != -1) {
        s->enemy_wants[ent->id] = -1;
        had_wait = 1;
    }
    ent->artifact_wait_ticks = 0;
    pthread_mutex_unlock(&s->artifact_mutex);

    if (had_wait) {
        snprintf(buf, LOG_MSG_LEN, "%s wait state cleared", ent->name);
        log_push(s, buf);
    }
    clear_waiters_for_free_artifacts(s);
}
static int owner_hip_for_player(SharedState* s, int player_id) {
    if (!s->multiplayer_enabled || s->human_process_count <= 1) return 0;
    return player_id % s->human_process_count;
}

static int same_human_side(SharedState* s, int p1, int p2) {
    return owner_hip_for_player(s, p1) == owner_hip_for_player(s, p2);
}

static int alive_players_for_hip(SharedState* s, int hip_id) {
    int alive = 0;
    for (int i = 0; i < s->active_players; i++) {
        if (!s->players[i].alive) continue;
        if (owner_hip_for_player(s, i) == hip_id) alive++;
    }
    return alive;
}

static void check_pvp_winner(SharedState* s) {
    if (!s->pvp_enabled || s->human_process_count < 2) return;

    int alive0 = alive_players_for_hip(s, 0);
    int alive1 = alive_players_for_hip(s, 1);

    char buf[LOG_MSG_LEN];

    if (alive0 <= 0 && alive1 > 0) {
        s->pvp_winner_hip = 1;
        s->game_state = GAME_WON;
        snprintf(buf, LOG_MSG_LEN, "PVP WINNER: Local P2 defeated Local P1");
        log_push(s, buf);
    } else if (alive1 <= 0 && alive0 > 0) {
        s->pvp_winner_hip = 0;
        s->game_state = GAME_WON;
        snprintf(buf, LOG_MSG_LEN, "PVP WINNER: Local P1 defeated Local P2");
        log_push(s, buf);
    }
}

static void finish_defeat(SharedState* s, ActionRequest* req, Entity* tgt) {
    char buf[LOG_MSG_LEN];
    tgt->hp = 0;
    tgt->stamina = 0;
    tgt->stamina_fraction = 0.0;
    tgt->alive = 0;
    snprintf(buf, LOG_MSG_LEN, "%s has fallen!", tgt->name);
    log_push(s, buf);

    release_resources_on_death(s, tgt);

    if (tgt->kind == ENT_PLAYER) {
        sem_post(&s->player_turn_sem[tgt->id]);
    }

    if (tgt->kind == ENT_ENEMY) {
        s->enemies_killed++;
        snprintf(buf, LOG_MSG_LEN, "Enemies killed: %d/10", s->enemies_killed);
        log_push(s, buf);
        try_drop_weapon(s, req, tgt);
        if (s->enemies_killed >= 10) {
            retire_enemy_slot(tgt);
            sem_post(&s->enemy_turn_sem[tgt->id]);
            s->game_state = GAME_WON;
            log_push(s, "GAME WON! Players defeated required enemies.");
        } else if (s->total_enemies_spawned < 10) {
            respawn_enemy(s, tgt->id);
        } else {
            retire_enemy_slot(tgt);
            sem_post(&s->enemy_turn_sem[tgt->id]);
            log_push(s, "No respawn: total enemies spawned already 10/10");
        }
    } else if (tgt->kind == ENT_PLAYER) {
    if (s->pvp_enabled) {
        check_pvp_winner(s);
        return;
    }

    int alive_players = 0;
    for (int i = 0; i < s->active_players; i++)
        if (s->players[i].alive) alive_players++;
    if (alive_players <= 0) {
        s->game_state = GAME_LOST;
        log_push(s, "GAME LOST! All players defeated.");
    }
}
}

static const char* action_name(int action) {
    switch (action) {
        case ACT_STRIKE: return "ACT_STRIKE";
        case ACT_EXHAUST: return "ACT_EXHAUST";
        case ACT_USE_WEAPON: return "ACT_USE_WEAPON";
        case ACT_SWAP_IN: return "ACT_SWAP_IN";
        case ACT_HEAL: return "ACT_HEAL";
        case ACT_SKIP: return "ACT_SKIP";
        case ACT_ULTIMATE: return "ACT_ULTIMATE";
        case ACT_PICKUP: return "ACT_PICKUP";
        case ACT_ACQUIRE_ARTIFACT: return "ACT_ACQUIRE_ARTIFACT";
        case ACT_RELEASE_ARTIFACT: return "ACT_RELEASE_ARTIFACT";
        case ACT_STUN_SIGNAL: return "ACT_STUN_SIGNAL";
        case ACT_QUIT: return "ACT_QUIT";
        default: return "ACT_NONE";
    }
}

/* Apply one submitted action. Gameplay changes are kept inside the arbiter. */
static void apply_action(SharedState* s, ActionRequest* req) {
    char buf[LOG_MSG_LEN];

    Entity* actor = (req->submitter_kind == ENT_PLAYER)
                      ? &s->players[req->submitter_id]
                      : &s->enemies[req->submitter_id];

    if (req->action == ACT_QUIT) {
        snprintf(buf, LOG_MSG_LEN, "%s requested QUIT",
                 actor->name);
        log_push(s, buf);
        write(STDOUT_FILENO, "[HIP] sending SIGTERM to arbiter (quit)\n", 40);
        kill(s->arbiter_pid, SIGTERM);
        actor->stamina = 0;
        actor->stamina_fraction = 0.0;
        return;
    }

    if (!actor->alive) return;
    snprintf(buf, LOG_MSG_LEN, "%s submitted %s",
             actor->name, action_name(req->action));
    log_push(s, buf);
    if (req->submitter_kind == ENT_PLAYER && req->action != ACT_PICKUP) {
        mark_drops_ignored_by_player(s, actor->name);
    }

    switch (req->action) {
        case ACT_NONE:
            actor->stamina = 0;
            break;

        case ACT_STRIKE: {
            Entity* tgt = (req->target_kind == ENT_PLAYER)
                            ? &s->players[req->target_id]
                            : &s->enemies[req->target_id];
            if (!tgt->alive) break;

            int dmg = actor->damage;
            int old_hp = tgt->hp;
            tgt->hp -= dmg;
            if (tgt->hp < 0) tgt->hp = 0;
            snprintf(buf, LOG_MSG_LEN, "%s strikes %s for %d",
                     actor->name, tgt->name, dmg);
            log_push(s, buf);
            log_hp_change(s, tgt->name, old_hp, tgt->hp);

            if (tgt->hp <= 0) {
                finish_defeat(s, req, tgt);
            }
            actor->stamina = 0;
            break;
        }

        case ACT_EXHAUST: {
            Entity* tgt = (req->target_kind == ENT_PLAYER)
                            ? &s->players[req->target_id]
                            : &s->enemies[req->target_id];
            if (!tgt->alive) break;

            int drain = actor->damage;
            tgt->stamina -= drain;
            if (tgt->stamina < 0) tgt->stamina = 0;
            snprintf(buf, LOG_MSG_LEN, "%s drains %d stamina from %s",
                     actor->name, drain, tgt->name);
            log_push(s, buf);
            actor->stamina = 0;
            break;
        }

        case ACT_HEAL: {
            int heal = actor->hp_max / 10;
            int old_hp = actor->hp;
            actor->hp += heal;
            if (actor->hp > actor->hp_max) actor->hp = actor->hp_max;
            snprintf(buf, LOG_MSG_LEN, "%s heals from %d to %d",
                     actor->name, old_hp, actor->hp);
            log_push(s, buf);
            actor->stamina = 0;
            break;
        }

        case ACT_SKIP: {
            snprintf(buf, LOG_MSG_LEN, "%s skips turn", actor->name);
            log_push(s, buf);
            actor->stamina = actor->stamina_max / 2;
            break;
        }

        case ACT_USE_WEAPON: {
            Entity* tgt = NULL;

if (req->target_kind == ENT_PLAYER) {
    if (req->target_id < 0 || req->target_id >= s->active_players) {
        actor->stamina = 0;
        break;
    }

    if (s->pvp_enabled &&
        req->submitter_kind == ENT_PLAYER &&
        same_human_side(s, req->submitter_id, req->target_id)) {
        snprintf(buf, LOG_MSG_LEN, "%s cannot use weapon on teammate %s",
                 actor->name, s->players[req->target_id].name);
        log_push(s, buf);
        actor->stamina = 0;
        break;
    }

    tgt = &s->players[req->target_id];
} else {
    if (req->target_id < 0 || req->target_id >= s->active_enemies) {
        actor->stamina = 0;
        break;
    }
    tgt = &s->enemies[req->target_id];
}

            if (!tgt->alive) {
                actor->stamina = 0;
                break;
            }

            int slot = req->weapon_slot;
            int item_id = -1;
            pthread_mutex_lock(&s->inv_mutex);
            if (slot >= 0 && slot < INVENTORY_SLOTS &&
                s->inventory[req->submitter_id][slot].occupied) {
                item_id = s->inventory[req->submitter_id][slot].item_id;
            }
            pthread_mutex_unlock(&s->inv_mutex);

            if (item_id < 0) {
                snprintf(buf, LOG_MSG_LEN, "%s has no weapon in slot %d",
                         actor->name, slot);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }
            const ItemDef* def = find_item(item_id);
            int dmg = def ? def->dmg_bonus : actor->damage;

            int old_hp = tgt->hp;
            tgt->hp -= dmg;
            if (tgt->hp < 0) tgt->hp = 0;
            snprintf(buf, LOG_MSG_LEN, "%s uses %s on %s for %d",
                     actor->name, def ? def->name : "weapon", tgt->name, dmg);
            log_push(s, buf);
            log_hp_change(s, tgt->name, old_hp, tgt->hp);

            if (tgt->hp <= 0) {
                finish_defeat(s, req, tgt);
            }
            actor->stamina = 0;
            break;
        }

        case ACT_PICKUP: {
            if (req->submitter_kind != ENT_PLAYER) {
                snprintf(buf, LOG_MSG_LEN, "%s cannot carry weapon drops", actor->name);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }

            int dslot = req->drop_slot;
            if (dslot < 0 || dslot >= MAX_DROPS) { actor->stamina = 0; break; }

            pthread_mutex_lock(&s->drops_mutex);
            if (!s->drops[dslot].active) {
                pthread_mutex_unlock(&s->drops_mutex);
                snprintf(buf, LOG_MSG_LEN, "%s: drop %d not available", actor->name, dslot);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }
            int item_id = s->drops[dslot].item_id;
            pthread_mutex_unlock(&s->drops_mutex);

            const ItemDef* def = find_item(item_id);
            int placed = add_item_with_swap(s, req->submitter_id, item_id, actor->name);

            pthread_mutex_lock(&s->drops_mutex);
            if (placed >= 0) {
                s->drops[dslot].active = 0;
                snprintf(buf, LOG_MSG_LEN, "%s picked up %s",
                         actor->name, def ? def->name : "weapon");
            } else {
                snprintf(buf, LOG_MSG_LEN, "%s: no inventory space for %s",
                         actor->name, def ? def->name : "weapon");
            }
            pthread_mutex_unlock(&s->drops_mutex);
            log_push(s, buf);
            actor->stamina = 0;
            break;
        }

        case ACT_SWAP_IN: {
            int sslot = req->storage_slot;
            int item_id = -1, sstart = -1, ssize = 0;
            if (!storage_take_item(s, req->submitter_id, sslot,
                                   &item_id, &sstart, &ssize)) {
                snprintf(buf, LOG_MSG_LEN, "%s: nothing in storage slot %d",
                         actor->name, sslot);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }

            const ItemDef* def = find_item(item_id);
            if (!def) {
                storage_restore_item(s, req->submitter_id, item_id, sstart, ssize);
                actor->stamina = 0;
                break;
            }
            if (is_artifact_inventory_item(item_id)) {
                int art = (item_id == 1) ? ART_SOLAR :
                          (item_id == 2) ? ART_LUNAR : ART_ECLIPSE;
                snprintf(buf, LOG_MSG_LEN,
                         "%s cannot swap in %s; use Get %s instead",
                         actor->name, def->name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }

            int placed = add_item_with_swap(s, req->submitter_id, item_id, actor->name);

            if (placed >= 0) {
                snprintf(buf, LOG_MSG_LEN, "%s swapped in %s from storage slots %d-%d",
                         actor->name, def->name, sstart, sstart + ssize - 1);
                log_push(s, buf);
                log_push(s, "Swap In costs full turn");
                snprintf(buf, LOG_MSG_LEN, "%s can be used next turn", def->name);
            } else {
                storage_restore_item(s, req->submitter_id, item_id, sstart, ssize);
                snprintf(buf, LOG_MSG_LEN, "%s: swap-in failed (no space)", actor->name);
            }
            log_push(s, buf);
            actor->stamina = 0;
            break;
        }

        case ACT_ULTIMATE: {
            if (req->submitter_kind != ENT_PLAYER) { actor->stamina = 0; break; }
            int has_solar = s->players[req->submitter_id].holds_artifact[ART_SOLAR];
            int has_lunar = s->players[req->submitter_id].holds_artifact[ART_LUNAR];
            int inv_solar = player_inventory_contains_item(s, req->submitter_id, 1);
            int inv_lunar = player_inventory_contains_item(s, req->submitter_id, 2);

            if (!has_solar || !has_lunar || !inv_solar || !inv_lunar) {
                snprintf(buf, LOG_MSG_LEN, "%s tried Ultimate but needs Solar+Lunar in active inventory",
                         actor->name);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }

            /* Ultimate is an OS-level pause: SIGSTOP now, SIGALRM -> SIGCONT later. */
            snprintf(buf, LOG_MSG_LEN, "%s triggered Ultimate", actor->name);
            log_push(s, buf);

            if (s->asp_pid > 0) {
                kill(s->asp_pid, SIGSTOP);
                write(STDOUT_FILENO, "[ULTIMATE] SIGSTOP sent to ASP\n", 31);
                log_push(s, "SIGSTOP sent to ASP: Ultimate freeze 10s");
            }
            alarm_arm_ultimate_resume(s->asp_pid, 10);   /* handler SIGCONT's ASP */
            snprintf(buf, LOG_MSG_LEN,
                     "%s unleashes ULTIMATE! ASP frozen 10 s!", actor->name);
            log_push(s, buf);

            log_push(s, "Ultimate active: ASP suspended by SIGSTOP/SIGALRM/SIGCONT");
            snprintf(buf, LOG_MSG_LEN, "%s consumed/released Solar Core and Lunar Blade",
                     actor->name);
            log_push(s, buf);
            arbiter_release_artifact(s, ENT_PLAYER, req->submitter_id, ART_SOLAR);
            arbiter_release_artifact(s, ENT_PLAYER, req->submitter_id, ART_LUNAR);
            snprintf(buf, LOG_MSG_LEN, "%s freed inventory slots 0-19 from Ultimate artifacts",
                     actor->name);
            log_push(s, buf);
            log_push(s, "Solar Core is now free");
            log_push(s, "Lunar Blade is now free");
            clear_waiters_for_free_artifacts(s);
            s->players[req->submitter_id].ultimate_cooldown = 15;
            actor->stamina = 0;
            break;
        }

        /*
           Stuns are delivered to the target controller by SIGUSR1. Enemy
           targets go to ASP. player targets go to the owning HIP process.
           This keeps the interruption asynchronous and avoids polling/pipe
           paths for the stun itself.
           */
        case ACT_STUN_SIGNAL: {
            Entity* stunned = NULL;
            if (req->target_kind == ENT_PLAYER) {
                int pi = req->target_id;
                if (pi < 0 || pi >= s->active_players || !s->players[pi].alive) {
                    actor->stamina = 0;
                    break;
                }
                stunned = &s->players[pi];
                long long now_ms = current_time_ms();
                stunned->stunned_until_ms = now_ms + 3000LL;
                stunned->stunned_ticks = 3;
                s->stun_target_player = pi;
                int hip_owner = owner_hip_for_player(s, pi);
                pid_t target_hip = s->hip_pids[hip_owner];
                if (target_hip <= 0) target_hip = s->hip_pid;
                if (target_hip > 0) {
                    pid_t target_tid = s->player_thread_tids[pi];
                    signal_thread_or_process(target_hip, target_tid, SIGUSR1);
                    write(STDOUT_FILENO,
                          "[SIGNAL] SIGUSR1 (stun) sent to HIP thread\n",
                          sizeof("[SIGNAL] SIGUSR1 (stun) sent to HIP thread\n") - 1);
                    snprintf(buf, LOG_MSG_LEN, "SIGUSR1 sent to HIP thread: stun %s for 3s",
                             stunned->name);
                    log_push(s, buf);
                }
                s->stun_target_player = -1;
            } else {
                int ei = req->target_id;
                if (ei < 0 || ei >= s->active_enemies || !s->enemies[ei].alive) {
                    actor->stamina = 0;
                    break;
                }
                stunned = &s->enemies[ei];
                long long now_ms = current_time_ms();
                stunned->stunned_until_ms = now_ms + 3000LL;
                stunned->stunned_ticks = 3;
                /* write target into shared state so ASP handler can read it */
                s->stun_target_enemy = ei;

                /* send SIGUSR1 to ASP — async delivery, no flag polling by ASP */
                if (s->asp_pid > 0) {
                    pid_t target_tid = s->enemy_thread_tids[ei];
                    signal_thread_or_process(s->asp_pid, target_tid, SIGUSR1);
                    write(STDOUT_FILENO,
                          "[SIGNAL] SIGUSR1 (stun) sent to ASP thread\n",
                          sizeof("[SIGNAL] SIGUSR1 (stun) sent to ASP thread\n") - 1);
                    snprintf(buf, LOG_MSG_LEN, "SIGUSR1 sent to ASP thread: stun %s for 3s",
                             stunned->name);
                    log_push(s, buf);
                }
                s->stun_target_enemy = -1;
            }

            snprintf(buf, LOG_MSG_LEN, "%s stuns %s!",
                     actor->name, stunned ? stunned->name : "target");
            log_push(s, buf);
            actor->stamina = 0;
            break;
        }

        case ACT_ACQUIRE_ARTIFACT: {
            int art = req->artifact_id;
            if (art < 0 || art >= ARTIFACT_COUNT) { actor->stamina = 0; break; }
            if (!s->artifact_active[art]) {
                snprintf(buf, LOG_MSG_LEN, "%s: %s is not in the world yet",
                         actor->name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                actor->stamina = 0;
                break;
            }
            if (actor->holds_artifact[art]) {
                pthread_mutex_lock(&s->artifact_mutex);
                if (req->submitter_kind == ENT_PLAYER)
                    s->player_wants[req->submitter_id] = -1;
                else
                    s->enemy_wants[req->submitter_id] = -1;
                pthread_mutex_unlock(&s->artifact_mutex);

                snprintf(buf, LOG_MSG_LEN, "%s already holds %s",
                         actor->name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                actor->artifact_wait_ticks = 0;
                actor->stamina = 0;
                break;
            }
            if (!arbiter_artifact_has_capacity(s, req->submitter_kind, req->submitter_id, art)) {
                pthread_mutex_lock(&s->artifact_mutex);
                if (req->submitter_kind == ENT_PLAYER)
                    s->player_wants[req->submitter_id] = -1;
                else
                    s->enemy_wants[req->submitter_id] = -1;
                pthread_mutex_unlock(&s->artifact_mutex);

                if (actor->holds_artifact[ART_SOLAR] &&
                    actor->holds_artifact[ART_LUNAR]) {
                    snprintf(buf, LOG_MSG_LEN,
                             "%s cannot carry %s because Solar + Lunar already fill capacity",
                             actor->name, ARTIFACT_NAMES[art]);
                } else {
                    snprintf(buf, LOG_MSG_LEN,
                             "%s cannot carry %s because artifact capacity is full",
                             actor->name, ARTIFACT_NAMES[art]);
                }
                log_push(s, buf);
                actor->artifact_wait_ticks = 0;
                actor->stamina = 0;
                break;
            }
            if (artifact_try_acquire(s, req->submitter_kind, req->submitter_id, art)) {
                int inventory_ok = sync_artifact_inventory_on_acquire(
                    s, req->submitter_kind, req->submitter_id, art);

                if (!inventory_ok) {
                    arbiter_release_artifact(s, req->submitter_kind,
                                             req->submitter_id, art);
                    pthread_mutex_lock(&s->artifact_mutex);
                    if (req->submitter_kind == ENT_PLAYER)
                        s->player_wants[req->submitter_id] = -1;
                    else
                        s->enemy_wants[req->submitter_id] = -1;
                    pthread_mutex_unlock(&s->artifact_mutex);
                    snprintf(buf, LOG_MSG_LEN, "%s could not acquire %s: no active inventory space",
                             actor->name, ARTIFACT_NAMES[art]);
                    log_push(s, buf);
                    actor->artifact_wait_ticks = 0;
                } else {
                    pthread_mutex_lock(&s->artifact_mutex);
                    if (req->submitter_kind == ENT_PLAYER)
                        s->player_wants[req->submitter_id] = -1;
                    else
                        s->enemy_wants[req->submitter_id] = -1;
                    pthread_mutex_unlock(&s->artifact_mutex);

                    snprintf(buf, LOG_MSG_LEN, "%s acquired %s",
                             actor->name, ARTIFACT_NAMES[art]);
                    log_push(s, buf);
                    actor->artifact_wait_ticks = 0;
                }
            } else {
                int holder = -1;
                int holder_kind = -1;
                pthread_mutex_lock(&s->artifact_mutex);
                if (req->submitter_kind == ENT_PLAYER)
                    s->player_wants[req->submitter_id] = art;
                else
                    s->enemy_wants[req->submitter_id]  = art;
                holder = s->artifact_holder[art];
                holder_kind = s->artifact_holder_kind[art];
                pthread_mutex_unlock(&s->artifact_mutex);

                actor->artifact_wait_ticks++;

                if (actor->artifact_wait_ticks >= 4) {
                    pthread_mutex_lock(&s->artifact_mutex);
                    if (req->submitter_kind == ENT_PLAYER)
                        s->player_wants[req->submitter_id] = -1;
                    else
                        s->enemy_wants[req->submitter_id]  = -1;
                    pthread_mutex_unlock(&s->artifact_mutex);

                    snprintf(buf, LOG_MSG_LEN, "%s gives up waiting for %s",
                             actor->name, ARTIFACT_NAMES[art]);
                    log_push(s, buf);
                    actor->artifact_wait_ticks = 0;
                } else {
                    const char* holder_name = "unknown";
                    if (holder >= 0) {
                        holder_name = (holder_kind == ENT_PLAYER)
                            ? s->players[holder].name
                            : s->enemies[holder].name;
                    }
                    snprintf(buf, LOG_MSG_LEN, "%s waits for %s held by %s",
                             actor->name, ARTIFACT_NAMES[art], holder_name);
                    log_push(s, buf);
                }
            }
            actor->stamina = 0;
            break;
        }

        case ACT_RELEASE_ARTIFACT: {
            int art = req->artifact_id;
            if (art < 0 || art >= ARTIFACT_COUNT) { actor->stamina = 0; break; }
            int had_artifact = actor->holds_artifact[art];
            if (had_artifact)
                arbiter_release_artifact(s, req->submitter_kind, req->submitter_id, art);
            pthread_mutex_lock(&s->artifact_mutex);
            if (req->submitter_kind == ENT_PLAYER &&
                s->player_wants[req->submitter_id] == art)
                s->player_wants[req->submitter_id] = -1;
            else if (req->submitter_kind == ENT_ENEMY &&
                     s->enemy_wants[req->submitter_id] == art)
                s->enemy_wants[req->submitter_id] = -1;
            pthread_mutex_unlock(&s->artifact_mutex);
            if (!had_artifact) {
                snprintf(buf, LOG_MSG_LEN, "%s does not hold %s",
                         actor->name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
            }
            clear_waiters_for_free_artifacts(s);
            actor->stamina = 0;
            break;
        }

        case ACT_QUIT:
            break;

    } /* end switch */

    static unsigned long global_tick = 0;
    actor->last_acted_tick = ++global_tick;
    actor->stamina_fraction = 0.0;
    s->current_turn_id   = -1;
    s->current_turn_kind = -1;

    /* Enemy responded before timeout, so the NPC alarm can be cleared. */
    if (req->submitter_kind == ENT_ENEMY) {
        if (g_npc_timeout_armed)
            alarm_disarm();
        s->npc_turn_active = 0;
    }
}

/* Wait for HIP/ASP actions, apply them serially, then wake the submitter. */
static void* action_thread(void* arg) {
    SharedState* s = (SharedState*) arg;

    while (s->game_state == GAME_RUNNING) {
        if (sem_wait_retry_until_running(&s->action_ready_sem, s) < 0) continue;
        if (s->game_state != GAME_RUNNING) break;

        pthread_mutex_lock(&s->action_mutex);
        if (s->pending_action.status == REQ_PENDING) {
            pthread_mutex_lock(&s->state_mutex);
            apply_action(s, &s->pending_action);
            pthread_mutex_unlock(&s->state_mutex);
            s->pending_action.status = REQ_DONE;
        }
        pthread_mutex_unlock(&s->action_mutex);
        sem_post(&s->action_done_sem);
    }
    return NULL;
}

static void check_eclipse_spawn(SharedState* s) {
    int spawned = 0;
    pthread_mutex_lock(&s->artifact_mutex);
    if (!s->artifact_active[ART_ECLIPSE] &&
        s->artifact_ever_held[ART_SOLAR] &&
        s->artifact_ever_held[ART_LUNAR]) {
        s->artifact_active[ART_ECLIPSE] = 1;
        spawned = 1;
    }
    pthread_mutex_unlock(&s->artifact_mutex);

    if (spawned) {
        log_push(s, "The Eclipse Relic appeared in the environment!");
        log_push(s, "Eclipse Relic joined the global artifact pool");
        write(STDOUT_FILENO, "[ARBITER] Eclipse Relic spawned\n", 32);
    }
}

/* Scheduler thread: fills stamina, chooses the next turn, and expires drops. */
static int arbiter_artifact_slot_cost(int art_id) {
    if (art_id == ART_SOLAR || art_id == ART_LUNAR) return 10;
    if (art_id == ART_ECLIPSE) return INVENTORY_SLOTS;
    return 0;
}

static int arbiter_artifact_slots_used(SharedState* s, int kind, int ent_id) {
    Entity* ent = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];
    int used = 0;
    for (int a = 0; a < ARTIFACT_COUNT; a++)
        if (ent->holds_artifact[a]) used += arbiter_artifact_slot_cost(a);
    return used;
}

static int arbiter_artifact_has_capacity(SharedState* s, int kind, int ent_id, int art_id) {
    Entity* ent = (kind == ENT_PLAYER) ? &s->players[ent_id] : &s->enemies[ent_id];
    if (ent->holds_artifact[art_id]) return 1;
    return arbiter_artifact_slots_used(s, kind, ent_id) +
           arbiter_artifact_slot_cost(art_id) <= INVENTORY_SLOTS;
}

static void clear_waiters_for_free_artifacts(SharedState* s) {
    char buf[LOG_MSG_LEN];

    pthread_mutex_lock(&s->artifact_mutex);
    for (int art = 0; art < ARTIFACT_COUNT; art++) {
        if (!s->artifact_active[art]) continue;
        if (s->artifact_holder[art] >= 0) continue;

        for (int p = 0; p < s->active_players; p++) {
            if (s->player_wants[p] != art) continue;
            if (!s->players[p].alive) {
                s->player_wants[p] = -1;
                s->players[p].artifact_wait_ticks = 0;
                continue;
            }
            if (!arbiter_artifact_has_capacity(s, ENT_PLAYER, p, art)) {
                s->player_wants[p] = -1;
                s->players[p].artifact_wait_ticks = 0;
                snprintf(buf, LOG_MSG_LEN, "%s cannot auto-acquire %s: capacity full",
                         s->players[p].name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                continue;
            }
            snprintf(buf, LOG_MSG_LEN, "%s was waiting for %s",
                     s->players[p].name, ARTIFACT_NAMES[art]);
            log_push(s, buf);
            s->artifact_holder[art] = p;
            s->artifact_holder_kind[art] = ENT_PLAYER;
            s->artifact_ever_held[art] = 1;
            s->players[p].holds_artifact[art] = 1;
            if (!sync_artifact_inventory_on_acquire(s, ENT_PLAYER, p, art)) {
                s->artifact_holder[art] = -1;
                s->artifact_holder_kind[art] = -1;
                s->players[p].holds_artifact[art] = 0;
                s->player_wants[p] = -1;
                s->players[p].artifact_wait_ticks = 0;
                snprintf(buf, LOG_MSG_LEN, "%s could not auto-acquire %s: no active inventory space",
                         s->players[p].name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                continue;
            }
            s->player_wants[p] = -1;
            s->players[p].artifact_wait_ticks = 0;
            snprintf(buf, LOG_MSG_LEN, "%s unblocked and acquired %s",
                     s->players[p].name, ARTIFACT_NAMES[art]);
            log_push(s, buf);
            goto next_artifact;
        }

        for (int e = 0; e < s->active_enemies; e++) {
            if (s->enemy_wants[e] != art) continue;
            if (!s->enemies[e].alive) {
                s->enemy_wants[e] = -1;
                s->enemies[e].artifact_wait_ticks = 0;
                continue;
            }
            if (!arbiter_artifact_has_capacity(s, ENT_ENEMY, e, art)) {
                s->enemy_wants[e] = -1;
                s->enemies[e].artifact_wait_ticks = 0;
                snprintf(buf, LOG_MSG_LEN, "%s cannot auto-acquire %s: capacity full",
                         s->enemies[e].name, ARTIFACT_NAMES[art]);
                log_push(s, buf);
                continue;
            }
            snprintf(buf, LOG_MSG_LEN, "%s was waiting for %s",
                     s->enemies[e].name, ARTIFACT_NAMES[art]);
            log_push(s, buf);
            s->artifact_holder[art] = e;
            s->artifact_holder_kind[art] = ENT_ENEMY;
            s->artifact_ever_held[art] = 1;
            s->enemies[e].holds_artifact[art] = 1;
            s->enemy_wants[e] = -1;
            s->enemies[e].artifact_wait_ticks = 0;
            snprintf(buf, LOG_MSG_LEN, "%s unblocked and acquired %s",
                     s->enemies[e].name, ARTIFACT_NAMES[art]);
            log_push(s, buf);
            goto next_artifact;
        }
next_artifact:
        ;
    }
    pthread_mutex_unlock(&s->artifact_mutex);
}

static void update_stun_displays(SharedState* s, char* buf) {
    long long now_ms = current_time_ms();
    pthread_mutex_lock(&s->state_mutex);

    for (int i = 0; i < MAX_PLAYERS; i++) {
        Entity* p = &s->players[i];
        if (!p->alive || p->stunned_until_ms < 0) {
            p->stunned_ticks = 0;
            continue;
        }
        if (now_ms >= p->stunned_until_ms) {
            p->stunned_ticks = 0;
            p->stunned_until_ms = -1;
            snprintf(buf, LOG_MSG_LEN, "%s stun expired", p->name);
            log_push(s, buf);
        } else {
            p->stunned_ticks = (int)((p->stunned_until_ms - now_ms + 999) / 1000);
            if (p->stunned_ticks < 1) p->stunned_ticks = 1;
        }
    }

    for (int i = 0; i < MAX_ENEMIES; i++) {
        Entity* e = &s->enemies[i];
        if (!e->alive || e->stunned_until_ms < 0) {
            e->stunned_ticks = 0;
            continue;
        }
        if (now_ms >= e->stunned_until_ms) {
            e->stunned_ticks = 0;
            e->stunned_until_ms = -1;
            snprintf(buf, LOG_MSG_LEN, "%s stun expired", e->name);
            log_push(s, buf);
        } else {
            e->stunned_ticks = (int)((e->stunned_until_ms - now_ms + 999) / 1000);
            if (e->stunned_ticks < 1) e->stunned_ticks = 1;
        }
    }

    pthread_mutex_unlock(&s->state_mutex);
}

static void* ticker_thread(void* arg) {
    SharedState* s = (SharedState*) arg;
    char buf[LOG_MSG_LEN];
    int combat_elapsed = 0;

    while (s->game_state == GAME_RUNNING) {
        usleep(TICK_POLL_USEC);
        combat_elapsed += TICK_POLL_USEC;
        update_stun_displays(s, buf);
        if (combat_elapsed < COMBAT_TICK_USEC) continue;
        combat_elapsed -= COMBAT_TICK_USEC;

        check_eclipse_spawn(s);

        int turn_kind_to_post = -1;
        int turn_id_to_post = -1;
        int arm_npc_timeout = 0;
        char turn_msg[LOG_MSG_LEN] = {0};

        pthread_mutex_lock(&s->state_mutex);

        long long now_ms = current_time_ms();
        double player_arrival[MAX_PLAYERS];
        double enemy_arrival[MAX_ENEMIES];
        for (int i = 0; i < MAX_PLAYERS; i++) player_arrival[i] = 1e9;
        for (int i = 0; i < MAX_ENEMIES; i++) enemy_arrival[i] = 1e9;

        for (int i = 0; i < MAX_PLAYERS; i++) {
            Entity* p = &s->players[i];
            if (!p->alive) continue;
            if (p->ultimate_cooldown > 0) p->ultimate_cooldown--;
            if (now_ms < p->stunned_until_ms) continue;
            if (p->stamina < p->stamina_max) {
                p->stamina_fraction += p->speed * COMBAT_TICK_SECONDS;
                int gain = (int)p->stamina_fraction;
                if (gain > 0) {
                    p->stamina += gain;
                    p->stamina_fraction -= gain;
                }
                if (p->stamina >= p->stamina_max) {
                    p->stamina = p->stamina_max;
                    p->stamina_fraction = 0.0;
                }
            }
            double remaining = (double)p->stamina_max -
                               (double)p->stamina -
                               p->stamina_fraction;
            player_arrival[i] = (remaining <= 0.0)
                ? 0.0
                : remaining / (double)p->speed;
        }

        for (int i = 0; i < MAX_ENEMIES; i++) {
            Entity* e = &s->enemies[i];
            if (!e->alive) continue;
            if (now_ms < e->stunned_until_ms) continue;
            if (e->stamina < e->stamina_max) {
                e->stamina_fraction += e->speed * COMBAT_TICK_SECONDS;
                int gain = (int)e->stamina_fraction;
                if (gain > 0) {
                    e->stamina += gain;
                    e->stamina_fraction -= gain;
                }
                if (e->stamina >= e->stamina_max) {
                    e->stamina = e->stamina_max;
                    e->stamina_fraction = 0.0;
                }
            }
            double remaining = (double)e->stamina_max -
                               (double)e->stamina -
                               e->stamina_fraction;
            enemy_arrival[i] = (remaining <= 0.0)
                ? 0.0
                : remaining / (double)e->speed;
        }

        if (s->current_turn_id == -1) {
            int asp_suspended_for_ultimate = (g_ultimate_asp_pid > 0);
            int best_kind = -1, best_id = -1;
            double best_arrival = 1e9;
            unsigned long oldest_tick = (unsigned long)-1;

            for (int i = 0; i < MAX_ENEMIES; i++) {
                Entity* e = &s->enemies[i];
                if (asp_suspended_for_ultimate) continue;
                if (!e->alive || now_ms < e->stunned_until_ms) continue;
                if (e->stamina < e->stamina_max) continue;
                if (enemy_arrival[i] < best_arrival ||
                    (enemy_arrival[i] == best_arrival &&
                     (unsigned long)e->last_acted_tick < oldest_tick)) {
                    best_kind = ENT_ENEMY;
                    best_id = e->id;
                    best_arrival = enemy_arrival[i];
                    oldest_tick = e->last_acted_tick;
                }
            }

            for (int i = 0; i < MAX_PLAYERS; i++) {
                Entity* p = &s->players[i];
                if (!p->alive || now_ms < p->stunned_until_ms) continue;
                if (p->stamina < p->stamina_max) continue;
                if (player_arrival[i] < best_arrival ||
                    (player_arrival[i] == best_arrival &&
                     (unsigned long)p->last_acted_tick < oldest_tick)) {
                    best_kind = ENT_PLAYER;
                    best_id = p->id;
                    best_arrival = player_arrival[i];
                    oldest_tick = p->last_acted_tick;
                }
            }

            if (best_id != -1) {
                s->current_turn_kind = best_kind;
                s->current_turn_id   = best_id;

                Entity* actor = (best_kind == ENT_PLAYER)
                                ? &s->players[best_id]
                                : &s->enemies[best_id];

                snprintf(turn_msg, LOG_MSG_LEN,
                         "Turn: %s (stamina %d, arrival %.2fs)",
                         actor->name, actor->stamina, best_arrival);

                turn_kind_to_post = best_kind;
                turn_id_to_post = best_id;
                if (best_kind == ENT_ENEMY) {
                    s->npc_turn_active = 1;
                    arm_npc_timeout = 1;
                }
            }
        }
        pthread_mutex_unlock(&s->state_mutex);

        /* tick down weapon drops */
        pthread_mutex_lock(&s->drops_mutex);
        for (int d = 0; d < MAX_DROPS; d++) {
            if (!s->drops[d].active) continue;
            s->drops[d].ticks_remaining--;
            if (s->drops[d].ticks_remaining <= 0) {
                enemy_claim_drop_locked(s, d, buf);
                log_push(s, buf);
            }
        }
        pthread_mutex_unlock(&s->drops_mutex);

        if (turn_id_to_post != -1) {
            log_push(s, turn_msg);

            if (turn_kind_to_post == ENT_PLAYER) {
                sem_post(&s->player_turn_sem[turn_id_to_post]);
            } else {
                if (arm_npc_timeout) alarm_arm_npc_timeout(3);
                sem_post(&s->enemy_turn_sem[turn_id_to_post]);
            }
        }
    }
    return NULL;
}

/* Deadlock detector for the artifact wait graph. */
static const char* wait_graph_name(SharedState* s, int node) {
    if (node < MAX_PLAYERS) return s->players[node].name;
    return s->enemies[node - MAX_PLAYERS].name;
}

static int wait_graph_wants(SharedState* s, int node) {
    if (node < MAX_PLAYERS) return s->player_wants[node];
    return s->enemy_wants[node - MAX_PLAYERS];
}

static void* deadlock_thread(void* arg) {
    SharedState* s = (SharedState*) arg;
    char buf[LOG_MSG_LEN];
    const int N = MAX_PLAYERS + MAX_ENEMIES;

    while (s->game_state == GAME_RUNNING) {
        sleep(1);
        pthread_mutex_lock(&s->artifact_mutex);

        int next[N];
        for (int i = 0; i < N; i++) next[i] = -1;

        for (int p = 0; p < MAX_PLAYERS; p++) {
            if (!s->players[p].alive) continue;
            int wants = s->player_wants[p];
            if (wants < 0) continue;
            int holder = s->artifact_holder[wants];
            int kind   = s->artifact_holder_kind[wants];
            if (holder < 0) continue;
            next[p] = (kind == ENT_PLAYER) ? holder : (MAX_PLAYERS + holder);
        }
        for (int e = 0; e < MAX_ENEMIES; e++) {
            if (!s->enemies[e].alive) continue;
            int wants = s->enemy_wants[e];
            if (wants < 0) continue;
            int holder = s->artifact_holder[wants];
            int kind   = s->artifact_holder_kind[wants];
            if (holder < 0) continue;
            next[MAX_PLAYERS + e] = (kind == ENT_PLAYER) ? holder : (MAX_PLAYERS + holder);
        }

        int found_cycle_node = -1;
        for (int start = 0; start < N; start++) {
            if (next[start] < 0) continue;
            int slow = start, fast = start;
            while (1) {
                if (next[slow] < 0) break;
                slow = next[slow];
                if (next[fast] < 0) break;
                fast = next[fast];
                if (next[fast] < 0) break;
                fast = next[fast];
                if (slow == fast) { found_cycle_node = slow; break; }
            }
            if (found_cycle_node >= 0) break;
        }

        if (found_cycle_node >= 0) {
            s->deadlocks_detected++;
            int victim = found_cycle_node;
            int scan = found_cycle_node;
            for (int guard = 0; guard < N; guard++) {
                if (scan >= MAX_PLAYERS) { victim = scan; break; }
                scan = next[scan];
                if (scan < 0 || scan == found_cycle_node) break;
            }
            int kind   = (victim < MAX_PLAYERS) ? ENT_PLAYER : ENT_ENEMY;
            int id     = (victim < MAX_PLAYERS) ? victim : (victim - MAX_PLAYERS);
            Entity* v  = (kind == ENT_PLAYER) ? &s->players[id] : &s->enemies[id];
            int victim_held[ARTIFACT_COUNT];
            for (int a = 0; a < ARTIFACT_COUNT; a++)
                victim_held[a] = v->holds_artifact[a];

            int cur = found_cycle_node;
            char cycle_buf[LOG_MSG_LEN];
            int cycle_len = snprintf(cycle_buf, LOG_MSG_LEN,
                                     "DEADLOCK cycle:");
            for (int guard = 0; guard < N; guard++) {
                int wants = wait_graph_wants(s, cur);
                int holder_node = next[cur];
                if (wants < 0 || holder_node < 0) break;

                snprintf(buf, LOG_MSG_LEN, "Wait-for: %s wants %s held by %s",
                         wait_graph_name(s, cur),
                         ARTIFACT_NAMES[wants],
                         wait_graph_name(s, holder_node));
                log_push(s, buf);

                if (cycle_len < LOG_MSG_LEN) {
                    int wrote = snprintf(cycle_buf + cycle_len,
                                         LOG_MSG_LEN - cycle_len,
                                         " %s -> %s ->",
                                         wait_graph_name(s, cur),
                                         ARTIFACT_NAMES[wants]);
                    if (wrote > 0) cycle_len += wrote;
                }
                cur = holder_node;
                if (cur == found_cycle_node) {
                    if (cycle_len < LOG_MSG_LEN) {
                        snprintf(cycle_buf + cycle_len,
                                 LOG_MSG_LEN - cycle_len,
                                 " %s", wait_graph_name(s, found_cycle_node));
                    }
                    break;
                }
            }
            log_push(s, cycle_buf);

            snprintf(buf, LOG_MSG_LEN, "DEADLOCK detected! Forcing %s to release.",
                     v->name);
            log_push(s, buf);
            write(STDOUT_FILENO, "[ARBITER] DEADLOCK detected, resolving\n", 39);

            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                if (!victim_held[a]) continue;
                snprintf(buf, LOG_MSG_LEN, "Resolution: %s forced to release %s",
                         v->name, ARTIFACT_NAMES[a]);
                log_push(s, buf);
                s->artifact_holder[a] = -1;
                s->artifact_holder_kind[a] = -1;
                v->holds_artifact[a] = 0;
            }
            if (kind == ENT_PLAYER) s->player_wants[id] = -1;
            else                    s->enemy_wants[id] = -1;
            v->artifact_wait_ticks = 0;
            s->deadlocks_resolved++;
            pthread_mutex_unlock(&s->artifact_mutex);

            if (kind == ENT_PLAYER) {
                for (int a = 0; a < ARTIFACT_COUNT; a++) {
                    if (victim_held[a]) free_artifact_inventory_item(s, id, a);
                }
            }
            clear_waiters_for_free_artifacts(s);
            continue;
        }
        pthread_mutex_unlock(&s->artifact_mutex);
    }
    return NULL;
}

static pid_t spawn_child(const char* path, const char* label) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        execl(path, path, (char*) NULL);
        perror("execl");
        exit(1);
    }
    printf("[ARBITER] spawned %s, pid=%d\n", label, pid);
    return pid;
}

static pid_t spawn_hip_child(const char* path, int hip_id, int hip_count) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        char id_buf[16];
        char count_buf[16];
        snprintf(id_buf, sizeof(id_buf), "%d", hip_id);
        snprintf(count_buf, sizeof(count_buf), "%d", hip_count);
        setenv("CHRONO_HIP_ID", id_buf, 1);
        setenv("CHRONO_HIP_COUNT", count_buf, 1);
        execl(path, path, (char*) NULL);
        perror("execl");
        exit(1);
    }
    printf("[ARBITER] spawned HIP-GUI %d/%d, pid=%d\n",
           hip_id + 1, hip_count, pid);
    return pid;
}

static void terminate_hip_processes(void) {
    for (int i = 0; i < hip_process_count && i < MAX_HUMAN_PROCS; i++) {
        if (hip_pids[i] > 0) kill(hip_pids[i], SIGTERM);
    }
}


// Signal handlers used by the arbiter process.

static void on_sigint(int sig) {
    (void) sig;
    write(STDOUT_FILENO, "\n[ARBITER] SIGINT received, shutting down\n", 41);
    g_shutdown_requested = 1;
    terminate_hip_processes();
    if (asp_pid > 0) kill(asp_pid, SIGTERM);
}

/*
   Quit path: HIP submits ACT_QUIT, arbiter sends SIGTERM to itself,
   then this handler starts cleanup for HIP and ASP.
*/
static void on_sigterm(int sig) {
    (void) sig;
    write(STDOUT_FILENO, "\n[ARBITER] SIGTERM received (HIP quit) — shutting down\n", 55);
    g_shutdown_requested = 1;
    terminate_hip_processes();
    if (asp_pid > 0) kill(asp_pid, SIGTERM);
}

/*
   Shell-test signal path.
   These are not the normal UI actions, but they are useful during demo/debug.
*/
static void on_sigusr(int sig) {
    if (!shm) return;
    char buf[LOG_MSG_LEN];

    if (sig == SIGUSR1) {
        int alive[MAX_ENEMIES], n = 0;
        for (int i = 0; i < shm->active_enemies; i++)
            if (shm->enemies[i].alive) alive[n++] = i;
        if (n > 0) {
            int pick = alive[rand() % n];
            pthread_mutex_lock(&shm->state_mutex);
            shm->enemies[pick].stunned_until_ms = current_time_ms() + 3000LL;
            shm->enemies[pick].stunned_ticks = 3;
            pthread_mutex_unlock(&shm->state_mutex);
            snprintf(buf, LOG_MSG_LEN, "%s is STUNNED for 3s!",
                     shm->enemies[pick].name);
            log_push(shm, buf);
            write(STDOUT_FILENO, "[SIGNAL] STUN fired (arbiter SIGUSR1)\n", 38);
        }
    } else if (sig == SIGUSR2) {
        pthread_mutex_lock(&shm->state_mutex);
        long long until_ms = current_time_ms() + 10000LL;
        for (int i = 0; i < shm->active_enemies; i++)
            if (shm->enemies[i].alive) {
                shm->enemies[i].stunned_until_ms = until_ms;
                shm->enemies[i].stunned_ticks = 10;
            }
        pthread_mutex_unlock(&shm->state_mutex);
        log_push(shm, "ULTIMATE! All enemies frozen for 10s!");
        write(STDOUT_FILENO, "[SIGNAL] ULTIMATE fired (arbiter SIGUSR2)\n", 42);
    }
}

// Fallback for older menu builds. Current menu passes --party N.
static int read_party_size_from_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    int n = -1;
    fscanf(f, "%d", &n);
    fclose(f);
    remove(path);   /* consume it so stale values don't persist */
    return (n >= 1 && n <= 4) ? n : -1;
}

static int party_size_from_args(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--party") == 0 ||
            strcmp(argv[i], "-p") == 0) {
            int n = atoi(argv[i + 1]);
            return (n >= 1 && n <= 4) ? n : -1;
        }
    }
    return -1;
}

static int multiplayer_requested(int argc, char** argv) {
    int enabled = 0;
    const char* env = getenv("CHRONO_MULTIPLAYER");
    if (env && atoi(env) > 0) enabled = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--multiplayer") == 0 ||
            strcmp(argv[i], "--mp") == 0) {
            enabled = 1;
        } else if (strcmp(argv[i], "--single") == 0) {
            enabled = 0;
        }
    }
    return enabled;
}

static int pvp_requested(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pvp") == 0 ||
            strcmp(argv[i], "--versus") == 0) {
            return 1;
        }
    }

    const char* env = getenv("CHRONO_PVP");
    if (env && (
        strcmp(env, "1") == 0 ||
        strcmp(env, "true") == 0 ||
        strcmp(env, "TRUE") == 0 ||
        strcmp(env, "yes") == 0 ||
        strcmp(env, "YES") == 0
    )) {
        return 1;
    }

    return 0;
}
int main(int argc, char** argv) {
    int party_size = 0;
    const char* hip_path = "./game_uii";
    int multiplayer_enabled = multiplayer_requested(argc, argv);
    int pvp_enabled = pvp_requested(argc, argv);

    if (pvp_enabled) {
        multiplayer_enabled = 1;
    }
    hip_process_count = multiplayer_enabled ? MAX_HUMAN_PROCS : 1;

    int from_args = party_size_from_args(argc, argv);
    if (from_args > 0) {
        party_size = from_args;
        printf("=== Chrono Rift ===\n");
        printf("[ARBITER] party size %d received from menu args\n", party_size);
    } else {
        /* Older builds wrote the party size to /tmp instead of passing --party. */
        int from_file = read_party_size_from_file("/tmp/chrono_party_size");
        if (from_file > 0) {
            party_size = from_file;
            printf("=== Chrono Rift ===\n");
            printf("[ARBITER] party size %d received from legacy menu file\n", party_size);
        } else {
            /* fallback: CLI prompt (useful when running arbiter directly) */
            printf("=== Chrono Rift ===\n");
            printf("Choose party size (1-4): ");
            fflush(stdout);
            if (scanf("%d", &party_size) != 1 || party_size < 1 || party_size > 4) {
                fprintf(stderr, "Invalid party size. Must be 1-4.\n");
                return 1;
            }
            printf("[ARBITER] starting with %d player(s)\n", party_size);
        }
    }

    if (multiplayer_enabled && party_size < 2) {
        printf("[ARBITER] local multiplayer needs at least 2 players; using DUO\n");
        party_size = 2;
    }
    if (multiplayer_enabled) {
        printf("[ARBITER] BONUS local multiplayer enabled: %d HIP processes\n",
               hip_process_count);
    }

    /* Register the arbiter's process-level signal handlers. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    /* SIGTERM is the normal quit signal sent through ACT_QUIT. */
    sa.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa, NULL);

    /* SIGALRM is installed by the helper when timeout/Ultimate is armed. */

    /* SIGUSR1/2 kept for shell-level testing */
    sa.sa_handler = on_sigusr;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);

    shm_unlink(SHM_NAME);

    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); return 1; }
    if (ftruncate(fd, sizeof(SharedState)) < 0) {
        perror("ftruncate");
        close(fd);
        return 1;
    }

    shm = (SharedState*) mmap(NULL, sizeof(SharedState),
                              PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shm == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }
    close(fd);

    memset(shm, 0, sizeof(SharedState));

    shm->game_state        = GAME_INIT;
    shm->enemies_killed    = 0;
    shm->current_turn_kind = -1;
    shm->current_turn_id   = -1;

    /* Shared fields used by signals and process coordination. */
    shm->stun_target_enemy = -1;
    shm->stun_target_player = -1;
    shm->ultimate_pending  = 0;
    shm->npc_turn_active   = 0;
    shm->asp_pid           = -1;
    shm->hip_pid           = -1;
shm->multiplayer_enabled = multiplayer_enabled;
shm->human_process_count = hip_process_count;
shm->pvp_enabled = pvp_enabled;
shm->pvp_winner_hip = -1;

for (int i = 0; i < MAX_HUMAN_PROCS; i++) shm->hip_pids[i] = -1;
    setup_players(shm, party_size);
    setup_enemies(shm);
    clear_inventory(shm);
    clear_artifacts(shm);
    clear_log(shm);

    for (int i = 0; i < MAX_PLAYERS; i++) sem_init(&shm->player_turn_sem[i], 1, 0);
    for (int i = 0; i < MAX_ENEMIES; i++) sem_init(&shm->enemy_turn_sem[i],  1, 0);
    for (int i = 0; i < MAX_PLAYERS; i++) shm->player_thread_tids[i] = -1;
    for (int i = 0; i < MAX_ENEMIES; i++) shm->enemy_thread_tids[i] = -1;

    init_mutex_shared(&shm->inv_mutex);
    init_mutex_shared(&shm->artifact_mutex);
    init_mutex_shared(&shm->log_mutex);
    init_mutex_shared(&shm->state_mutex);
    init_mutex_shared(&shm->drops_mutex);
    init_mutex_shared(&shm->action_mutex);

    for (int i = 0; i < MAX_DROPS; i++) shm->drops[i].active = 0;
    log_balance_settings(shm);
    log_enemy_lifecycle_settings(shm);

    for (int i = 0; i < party_size; i++) {
        int placed = inv_add(shm, i, 8);   /* starter Splinter Stick */
        if (placed >= 0)
            log_inventory_insert(shm, shm->players[i].name, 8, placed);
    }

    sem_init(&shm->action_ready_sem, 1, 0);
    sem_init(&shm->action_done_sem,  1, 0);

    shm->pending_action.status = REQ_EMPTY;
    shm->pending_action.action = ACT_NONE;

    shm->game_state  = GAME_RUNNING;
    shm->arbiter_pid = getpid();

    pthread_t ticker, deadlock_t, action_t;
    pthread_create(&ticker,     NULL, ticker_thread,   shm);
    pthread_create(&deadlock_t, NULL, deadlock_thread, shm);
    pthread_create(&action_t,   NULL, action_thread,   shm);

    printf("[ARBITER] shm ready, pid=%d\n", getpid());
    printf("[ARBITER] players=%d enemies=%d\n",
           shm->active_players, shm->active_enemies);
    if (multiplayer_enabled) {
    printf("[ARBITER] BONUS local multiplayer enabled: %d HIP processes\n",
           hip_process_count);
}

if (pvp_enabled) {
    printf("[ARBITER] PVP mode enabled: Local P1 vs Local P2\n");
    log_push(shm, "PVP mode enabled: Local P1 vs Local P2");
}
    usleep(100000);

    for (int i = 0; i < hip_process_count; i++) {
        hip_pids[i] = spawn_hip_child(hip_path, i, hip_process_count);
    }
    hip_pid = hip_pids[0];
    asp_pid = spawn_child("./aspp", "ASP");

    /* Store child PIDs in shared memory so processes can signal each other. */
    pthread_mutex_lock(&shm->state_mutex);
    shm->asp_pid = asp_pid;
    shm->hip_pid = hip_pid;
    shm->multiplayer_enabled = multiplayer_enabled;
    shm->human_process_count = hip_process_count;
    for (int i = 0; i < MAX_HUMAN_PROCS; i++) shm->hip_pids[i] = hip_pids[i];
    pthread_mutex_unlock(&shm->state_mutex);

    int spawn_failed = (asp_pid < 0);
    for (int i = 0; i < hip_process_count; i++) {
        if (hip_pids[i] < 0) spawn_failed = 1;
    }
    if (spawn_failed) {
        fprintf(stderr, "[ARBITER] failed to spawn children\n");
        terminate_hip_processes();
        if (asp_pid > 0) kill(asp_pid, SIGTERM);
        destroy_shared_sync(shm);
        munmap(shm, sizeof(SharedState));
        shm = NULL;
        shm_unlink(SHM_NAME);
        return 1;
    }

    unsigned long last_seen = 0;

    while (shm->game_state == GAME_RUNNING) {
        sleep(1);

        if (g_shutdown_requested) {
            pthread_mutex_lock(&shm->state_mutex);
            shm->game_state = GAME_QUIT;
            pthread_mutex_unlock(&shm->state_mutex);
            break;
        }

        /* NPC timeout alarm: handler only records the timeout; the main loop
           performs shared-state mutation safely outside signal context. */
        if (g_npc_timeout_fired) {
            g_npc_timeout_fired = 0;

            if (shm->npc_turn_active && shm->current_turn_kind == ENT_ENEMY) {
                int eid = shm->current_turn_id;
                write(STDOUT_FILENO,
                      "[ARBITER] NPC timeout — force-skipping enemy\n", 46);

                log_push(shm, "SIGALRM fired: NPC 3s timeout");
                pthread_mutex_lock(&shm->action_mutex);
                shm->pending_action.status         = REQ_PENDING;
                shm->pending_action.action         = ACT_SKIP;
                shm->pending_action.submitter_kind = ENT_ENEMY;
                shm->pending_action.submitter_id   = eid;
                pthread_mutex_unlock(&shm->action_mutex);

                sem_post(&shm->action_ready_sem);
                /* action_thread will apply it and post action_done_sem;
                   ASP's sem_wait on action_done_sem will unblock it too */
            }
        }
        /* print new log lines */
        pthread_mutex_lock(&shm->log_mutex);
        unsigned long now_total = shm->log.total_written;
        if (now_total > last_seen) {
            unsigned long missed = now_total - last_seen;
            if (missed > LOG_SLOTS) missed = LOG_SLOTS;
            int start = (shm->log.head - (int)missed + LOG_SLOTS) % LOG_SLOTS;
            for (unsigned long i = 0; i < missed; i++) {
                int slot = (start + (int)i) % LOG_SLOTS;
                printf("[LOG] %s\n", shm->log.msgs[slot]);
            }
            last_seen = now_total;
        }
        pthread_mutex_unlock(&shm->log_mutex);

        if (shm->game_state != GAME_RUNNING) break;

        if (count_alive(shm->players, MAX_PLAYERS) == 0) {
            shm->game_state = GAME_LOST;
            log_push(shm, "DEFEAT! All players have fallen.");
            printf("[ARBITER] game lost!\n");
            break;
        }
        if (shm->enemies_killed >= 10) {
            shm->game_state = GAME_WON;
            log_push(shm, "VICTORY! 10 enemies slain.");
            printf("[ARBITER] game won!\n");
            break;
        }
    }

    /* wake all waiting threads cleanly */
    for (int i = 0; i < MAX_PLAYERS; i++) sem_post(&shm->player_turn_sem[i]);
    for (int i = 0; i < MAX_ENEMIES; i++) sem_post(&shm->enemy_turn_sem[i]);
    sem_post(&shm->action_ready_sem);

    pthread_join(ticker, NULL);
    pthread_join(deadlock_t, NULL);
    pthread_join(action_t, NULL);

    int status;
    for (int i = 0; i < hip_process_count; i++) {
        if (hip_pids[i] <= 0) continue;
        waitpid(hip_pids[i], &status, 0);
        if (WIFEXITED(status)) {
            printf("[ARBITER] HIP %d exited (%d)\n", i + 1, WEXITSTATUS(status));
        } else if (WIFSIGNALED(status)) {
            printf("[ARBITER] HIP %d stopped by signal %d\n", i + 1, WTERMSIG(status));
        }
    }
    waitpid(asp_pid, &status, 0);
    if (WIFEXITED(status)) {
        printf("[ARBITER] ASP exited (%d)\n", WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        printf("[ARBITER] ASP stopped by signal %d\n", WTERMSIG(status));
    }
    printf("[ARBITER] deadlocks detected: %d, resolved: %d\n",
           shm->deadlocks_detected, shm->deadlocks_resolved);

    destroy_shared_sync(shm);
    munmap(shm, sizeof(SharedState));
    shm = NULL;
    shm_unlink(SHM_NAME);
    printf("[ARBITER] cleaned up, bye\n");
    return 0;
}
