
#include <SFML/Graphics.hpp>
#include <pthread.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include <csignal>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <deque>
#include <algorithm>

/* Shared memory structs and helper functions used by HIP. */
#include "../arbiter/shared.h"
#include "../arbiter/shared_helpers.h"
#include "../arbiter/inventory.h"
#include "../arbiter/artifact.h"

/* UI-side state. The real game state still lives in shared memory. */
static SharedState* shm = nullptr;
static int g_hip_id = 0;
static int g_hip_count = 1;
static volatile int g_render_thread_running = 1;
static volatile unsigned long g_render_snapshots = 0;

static int clamp_int(int v, int lo, int hi) {
    return std::max(lo, std::min(v, hi));
}

static bool owns_player(int player_id) {
    return g_hip_count <= 1 || (player_id % g_hip_count) == g_hip_id;
}

static std::string controlled_players_label(int active_players) {
    std::string label;
    for (int i = 0; i < active_players && i < MAX_PLAYERS; i++) {
        if (!owns_player(i)) continue;
        if (!label.empty()) label += ",";
        label += "P" + std::to_string(i + 1);
    }
    return label.empty() ? "none" : label;
}

/* Player threads use this to tell the SFML loop whose turn needs input. */
struct TurnEvent { int player_id; bool active; };
static pthread_mutex_t     g_turn_mutex = PTHREAD_MUTEX_INITIALIZER;
static TurnEvent           g_turn = {-1, false};

/* Click choices written by the SFML thread and read by the player thread. */
static pthread_mutex_t     g_input_mutex = PTHREAD_MUTEX_INITIALIZER;
static int                 g_chosen_enemy = -1;
static int                 g_chosen_player_target = -1;
static int                 g_chosen_drop = -1;
static int                 g_chosen_storage = -1;
static int                 g_acquire_artifact = -1;
static int                 g_release_artifact = -1;
static int                 g_target_action = ACT_USE_WEAPON;
static int                 g_do_heal = 0;
static int                 g_do_skip = 0;
static int                 g_do_quit = 0;
static int                 g_do_ultimate = 0;

/*
   Local copy of shared memory for drawing.
   We copy under short locks, then the UI can render without holding shm locks.
*/
struct ShmSnapshot {
    int  game_state;
    int  enemies_killed;
    int  initial_enemies_spawned;
    int  total_enemies_spawned;
    int  active_players;
    int  active_enemies;
    int  current_turn_kind;
    int  current_turn_id;
    int  stun_target_enemy;
    int  ultimate_pending;
    int  ultimate_player_id;
    int  npc_turn_active;
    int  deadlocks_detected;
    int  deadlocks_resolved;
    pid_t arbiter_pid;
    pid_t asp_pid;
    pid_t hip_pid;
    int multiplayer_enabled;
    int human_process_count;
    pid_t hip_pids[MAX_HUMAN_PROCS];
    int pvp_enabled;
    int pvp_winner_hip;
    Entity     players[MAX_PLAYERS];
    Entity     enemies[MAX_ENEMIES];

    int        artifact_holder[ARTIFACT_COUNT];
    int        artifact_holder_kind[ARTIFACT_COUNT];
    int        artifact_active[ARTIFACT_COUNT];
    int        player_wants[MAX_PLAYERS];
    int        enemy_wants[MAX_ENEMIES];


    WeaponDrop drops[MAX_DROPS];
    InvSlot    inventory[MAX_PLAYERS][INVENTORY_SLOTS];
    InvSlot    storage[MAX_PLAYERS][STORAGE_SLOTS];
};

static void take_snapshot(SharedState* s, ShmSnapshot& out) {
    /* Keep the lock order consistent: state -> artifact -> drops -> inventory. */
    pthread_mutex_lock(&s->state_mutex);
    out.game_state         = s->game_state;
    out.enemies_killed     = s->enemies_killed;
    out.initial_enemies_spawned = s->initial_enemies_spawned;
    out.total_enemies_spawned   = s->total_enemies_spawned;
    out.active_players     = s->active_players;
    out.active_enemies     = s->active_enemies;
    out.current_turn_kind  = s->current_turn_kind;
    out.current_turn_id    = s->current_turn_id;
    out.stun_target_enemy  = s->stun_target_enemy;
    out.ultimate_pending   = s->ultimate_pending;
    out.ultimate_player_id = s->ultimate_player_id;
    out.npc_turn_active    = s->npc_turn_active;
    out.arbiter_pid        = s->arbiter_pid;
    out.asp_pid            = s->asp_pid;
    out.hip_pid            = s->hip_pid;
    out.multiplayer_enabled = s->multiplayer_enabled;
    out.human_process_count = s->human_process_count;
    memcpy(out.hip_pids, s->hip_pids, sizeof(out.hip_pids));
    out.pvp_enabled = s->pvp_enabled;
    out.pvp_winner_hip = s->pvp_winner_hip;
    memcpy(out.players, s->players, sizeof(out.players));
    memcpy(out.enemies, s->enemies, sizeof(out.enemies));
    pthread_mutex_unlock(&s->state_mutex);

    pthread_mutex_lock(&s->artifact_mutex);
    memcpy(out.artifact_holder,      s->artifact_holder,      sizeof(out.artifact_holder));
    memcpy(out.artifact_holder_kind, s->artifact_holder_kind, sizeof(out.artifact_holder_kind));
    memcpy(out.artifact_active,      s->artifact_active,      sizeof(out.artifact_active));
    memcpy(out.player_wants,         s->player_wants,         sizeof(out.player_wants));
    memcpy(out.enemy_wants,          s->enemy_wants,          sizeof(out.enemy_wants));
    out.deadlocks_detected = s->deadlocks_detected;
    out.deadlocks_resolved = s->deadlocks_resolved;
    pthread_mutex_unlock(&s->artifact_mutex);

    pthread_mutex_lock(&s->drops_mutex);
    memcpy(out.drops, s->drops, sizeof(out.drops));
    pthread_mutex_unlock(&s->drops_mutex);

    pthread_mutex_lock(&s->inv_mutex);
    memcpy(out.inventory, s->inventory, sizeof(out.inventory));
    memcpy(out.storage,   s->storage,   sizeof(out.storage));
    pthread_mutex_unlock(&s->inv_mutex);
}

static int count_owned_players(int active_players) {
    int count = 0;
    for (int i = 0; i < active_players && i < MAX_PLAYERS; i++) {
        if (owns_player(i)) count++;
    }
    return count;
}

static int count_owned_alive_players(const ShmSnapshot& snap) {
    int count = 0;
    for (int i = 0; i < snap.active_players && i < MAX_PLAYERS; i++) {
        if (owns_player(i) && snap.players[i].alive) count++;
    }
    return count;
}

// UI-side mirror of the combat log ring buffer.
static pthread_mutex_t         g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::deque<std::string> g_log_lines;
static void push_log(const std::string& s) {
    pthread_mutex_lock(&g_log_mutex);
    g_log_lines.push_front(s);
    if (g_log_lines.size() > 32) g_log_lines.pop_back();
    pthread_mutex_unlock(&g_log_mutex);
}
static void ui_log_shared(const std::string& s) {
    if (shm) log_push(shm, s.c_str());
    else     push_log(s);
}
static void sync_shared_log(SharedState* s, unsigned long& last_seen,
                            std::vector<std::string>& fresh_out) {
    fresh_out.clear();
    pthread_mutex_lock(&s->log_mutex);
    unsigned long now_total = s->log.total_written;
    if (now_total > last_seen) {
        unsigned long missed = now_total - last_seen;
        if (missed > LOG_SLOTS) missed = LOG_SLOTS;
        int start = (s->log.head - (int)missed + LOG_SLOTS) % LOG_SLOTS;
        for (unsigned long i = 0; i < missed; i++) {
            int slot = (start + (int)i) % LOG_SLOTS;
            if (s->log.msgs[slot][0] != '\0')
                fresh_out.emplace_back(s->log.msgs[slot]);
        }
        last_seen = now_total;
    }
    pthread_mutex_unlock(&s->log_mutex);
    for (const auto& m : fresh_out) push_log(m);
}

// Short red flash when an entity is hit.
struct HitFlash { int kind=-1; int id=-1; float timer=0.f; };
static pthread_mutex_t g_flash_mutex = PTHREAD_MUTEX_INITIALIZER;
static HitFlash   g_flash;
static void trigger_flash(int kind, int id) {
    pthread_mutex_lock(&g_flash_mutex);
    g_flash = {kind, id, 0.55f};
    pthread_mutex_unlock(&g_flash_mutex);
}

// Small projectile animation for attacks.
struct AttackAnim {
    bool         active = false;
    float        t = 0.f;
    sf::Vector2f from, to;
    sf::Color    color;
};
static pthread_mutex_t g_anim_mutex = PTHREAD_MUTEX_INITIALIZER;
static AttackAnim g_anim;

// Full-screen flash when Ultimate is triggered.
static pthread_mutex_t g_ult_mutex = PTHREAD_MUTEX_INITIALIZER;
static float g_ult_flash = 0.f;       
static float g_ult_text_timer = 0.f;  

/* Attach this HIP process to the arbiter-created shared memory segment. */
static SharedState* attach_shm() {
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd < 0) { perror("[UI] shm_open"); return nullptr; }
    SharedState* s = (SharedState*)mmap(nullptr, sizeof(SharedState),
                                        PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED) {
        perror("[UI] mmap");
        close(fd);
        return nullptr;
    }
    close(fd);
    return s;
}

static void request_quit_from_ui() {
    if (!shm) return;

    ActionRequest r{};
    r.action = ACT_QUIT;
    r.submitter_kind = ENT_PLAYER;
    r.submitter_id = 0;

    pthread_mutex_lock(&shm->state_mutex);
    for (int i = 0; i < shm->active_players; i++) {
        if (!owns_player(i) || !shm->players[i].alive) continue;
        r.submitter_id = i;
        break;
    }
    pthread_mutex_unlock(&shm->state_mutex);

    ui_log_shared("[UI] requested quit through Arbiter SIGTERM path");
    submit_action(shm, &r);
}

static void hip_sigusr1(int) {
    write(STDOUT_FILENO,
          "[HIP][SIGNAL] stun interrupt received\n",
          sizeof("[HIP][SIGNAL] stun interrupt received\n") - 1);
}

static void* render_observer_thread(void*) {
    ShmSnapshot snap{};
    while (g_render_thread_running && shm && shm->game_state == GAME_RUNNING) {
        take_snapshot(shm, snap);
        g_render_snapshots++;
        usleep(16666);
    }
    return nullptr;
}


// Player turn worker threads.

static void submit(ActionRequest& r) { submit_action(shm, &r); }

static const char* short_artifact_name(int art) {
    if (art == ART_SOLAR)   return "Solar";
    if (art == ART_LUNAR)   return "Lunar";
    if (art == ART_ECLIPSE) return "Eclipse";
    return "Artifact";
}

static const char* action_label(int action) {
    if (action == ACT_STRIKE) return "STRIKE";
    if (action == ACT_EXHAUST) return "EXHAUST";
    if (action == ACT_STUN_SIGNAL) return "STUN 3S";
    if (action == ACT_USE_WEAPON) return "BEST WEAP";
    return "ACTION";
}

static void* player_thread(void* arg) {
    int pid = *(int*)arg; free(arg);
    int turn_count = 0;
    pthread_mutex_lock(&shm->state_mutex);
    shm->player_thread_tids[pid] = (pid_t)syscall(SYS_gettid);
    pthread_mutex_unlock(&shm->state_mutex);

    while (shm->game_state == GAME_RUNNING) {
        if (sem_wait_retry_until_running(&shm->player_turn_sem[pid], shm) < 0)
            break;
        if (shm->game_state != GAME_RUNNING) break;
        if (!shm->players[pid].alive)        continue;

        Entity* me = &shm->players[pid];

        /* fast path: no enemies alive → auto skip */
        pthread_mutex_lock(&shm->state_mutex);
        int any_alive = 0;
        for (int i = 0; i < shm->active_enemies; i++)
            if (shm->enemies[i].alive) any_alive++;
        pthread_mutex_unlock(&shm->state_mutex);

        if (!any_alive) {
            ActionRequest r{}; r.action = ACT_SKIP;
            r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
            ui_log_shared(std::string("AUTO: ") + me->name +
                          " skipped because no enemies were alive");
            submit(r); turn_count++; continue;
        }

        /* tell UI: this player needs input */
        pthread_mutex_lock(&g_input_mutex);
        g_chosen_enemy      = -1;
        g_chosen_drop       = -1;
        g_chosen_storage    = -1;
        g_acquire_artifact  = -1;
        g_release_artifact  = -1;
        g_chosen_player_target = -1;
        g_target_action     = ACT_USE_WEAPON;
        g_do_heal     = 0;
        g_do_skip     = 0;
        g_do_quit     = 0;
        g_do_ultimate = 0;
        pthread_mutex_unlock(&g_input_mutex);

        pthread_mutex_lock(&g_turn_mutex);
        g_turn = {pid, true};
        pthread_mutex_unlock(&g_turn_mutex);
        ui_log_shared(std::string("Waiting for ") + me->name + " action...");

        /* poll for the user's choice */
        while (true) {
            pthread_mutex_lock(&g_input_mutex);
            int do_quit = g_do_quit;
            int do_heal = g_do_heal;
            int do_skip = g_do_skip;
            int chosen_drop = g_chosen_drop;
            int chosen_storage = g_chosen_storage;
            int acquire_artifact = g_acquire_artifact;
            int release_artifact = g_release_artifact;
            int do_ultimate = g_do_ultimate;
            int chosen_player_target = g_chosen_player_target;
            int chosen_enemy = g_chosen_enemy;
            int target_action = g_target_action;
            pthread_mutex_unlock(&g_input_mutex);

            if (do_quit) {
                ActionRequest r{}; r.action = ACT_QUIT;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                ui_log_shared(std::string(me->name) + " submitted ACT_QUIT");
                submit(r);
                pthread_mutex_lock(&g_turn_mutex);
                g_turn = {-1, false};
                pthread_mutex_unlock(&g_turn_mutex);
                return nullptr;
            }
            if (do_heal) {
                ActionRequest r{}; r.action = ACT_HEAL;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                ui_log_shared(std::string(me->name) + " submitted ACT_HEAL");
                submit(r); break;
            }
            if (do_skip) {
                ActionRequest r{}; r.action = ACT_SKIP;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                ui_log_shared(std::string(me->name) + " submitted ACT_SKIP");
                submit(r); break;
            }
            int dslot = chosen_drop;
            if (dslot >= 0) {
                ActionRequest r{}; r.action = ACT_PICKUP;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                r.drop_slot = dslot;
                ui_log_shared(std::string(me->name) + " submitted ACT_PICKUP");
                submit(r); break;
            }
            int sslot = chosen_storage;
            if (sslot >= 0) {
                ActionRequest r{}; r.action = ACT_SWAP_IN;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                r.storage_slot = sslot;
                ui_log_shared(std::string(me->name) + " submitted ACT_SWAP_IN");
                submit(r); break;
            }
            int acquire = acquire_artifact;
            if (acquire >= 0) {
                ActionRequest r{}; r.action = ACT_ACQUIRE_ARTIFACT;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                r.artifact_id = acquire;
                ui_log_shared(std::string(me->name) + " submitted ACT_ACQUIRE_ARTIFACT");
                submit(r); break;
            }
            int release = release_artifact;
            if (release >= 0) {
                ActionRequest r{}; r.action = ACT_RELEASE_ARTIFACT;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                r.artifact_id = release;
                ui_log_shared(std::string(me->name) + " submitted ACT_RELEASE_ARTIFACT");
                submit(r); break;
            }
            if (do_ultimate) {
                ActionRequest r{}; r.action = ACT_ULTIMATE;
                r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                ui_log_shared(std::string(me->name) + " submitted ACT_ULTIMATE");
                pthread_mutex_lock(&g_ult_mutex);
                g_ult_flash      = 1.f;
                g_ult_text_timer = 1.5f;
                pthread_mutex_unlock(&g_ult_mutex);
                submit(r); break;
            }
            int pi = chosen_player_target;
if (pi >= 0) {
    int targetAction = target_action;

    ActionRequest r{};
    r.submitter_kind = ENT_PLAYER;
    r.submitter_id = pid;
    r.target_kind = ENT_PLAYER;
    r.target_id = pi;

    if (targetAction == ACT_STUN_SIGNAL) {
        r.action = ACT_STUN_SIGNAL;
        ui_log_shared(std::string(me->name) + " submitted ACT_STUN_SIGNAL on " +
                      shm->players[pi].name);
        trigger_flash(ENT_PLAYER, pi);
    } else if (targetAction == ACT_EXHAUST) {
        r.action = ACT_EXHAUST;
        ui_log_shared(std::string(me->name) + " submitted ACT_EXHAUST on " +
                      shm->players[pi].name);
    } else if (targetAction == ACT_STRIKE) {
        r.action = ACT_STRIKE;
        ui_log_shared(std::string(me->name) + " submitted ACT_STRIKE on " +
                      shm->players[pi].name);
        trigger_flash(ENT_PLAYER, pi);
    } else {
        int best = inv_best_weapon_slot(shm, pid);
        if (best >= 0) {
            r.action = ACT_USE_WEAPON;
            r.weapon_slot = best;
            ui_log_shared(std::string(me->name) + " submitted ACT_USE_WEAPON on " +
                          shm->players[pi].name);
        } else {
            r.action = ACT_STRIKE;
            ui_log_shared(std::string(me->name) + " submitted ACT_STRIKE on " +
                          shm->players[pi].name);
        }
        trigger_flash(ENT_PLAYER, pi);
    }

    submit(r);
    break;
}
            int ei = chosen_enemy;
            if (ei >= 0) {
                int targetAction = target_action;
                if (targetAction == ACT_STUN_SIGNAL) {
                    ActionRequest r{}; r.action = ACT_STUN_SIGNAL;
                    r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                    r.target_kind    = ENT_ENEMY;  r.target_id    = ei;
                    ui_log_shared(std::string(me->name) + " submitted ACT_STUN_SIGNAL");
                    trigger_flash(ENT_ENEMY, ei);
                    submit(r);
                } else if (targetAction == ACT_EXHAUST) {
                    ActionRequest r{}; r.action = ACT_EXHAUST;
                    r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                    r.target_kind    = ENT_ENEMY;  r.target_id    = ei;
                    ui_log_shared(std::string(me->name) + " submitted ACT_EXHAUST");
                    submit(r);
                } else if (targetAction == ACT_STRIKE) {
                    ActionRequest r{}; r.action = ACT_STRIKE;
                    r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                    r.target_kind    = ENT_ENEMY;  r.target_id    = ei;
                    ui_log_shared(std::string(me->name) + " submitted ACT_STRIKE");
                    trigger_flash(ENT_ENEMY, ei);
                    submit(r);
                } else {
                    int best = inv_best_weapon_slot(shm, pid);
                    ActionRequest r{};
                    r.submitter_kind = ENT_PLAYER; r.submitter_id = pid;
                    r.target_kind    = ENT_ENEMY;  r.target_id    = ei;
                    if (best >= 0) {
                        r.action      = ACT_USE_WEAPON;
                        r.weapon_slot = best;
                        ui_log_shared(std::string(me->name) + " submitted ACT_USE_WEAPON");
                    } else {
                        r.action = ACT_STRIKE;
                        ui_log_shared(std::string(me->name) + " submitted ACT_STRIKE");
                    }
                    trigger_flash(ENT_ENEMY, ei);
                    submit(r);
                }
                break;
            }
            usleep(16000);
        }

        pthread_mutex_lock(&g_turn_mutex);
        g_turn = {-1, false};
        pthread_mutex_unlock(&g_turn_mutex);
        pthread_mutex_lock(&g_input_mutex);
        g_chosen_enemy = -1; g_chosen_drop = -1; g_chosen_storage = -1;
        g_acquire_artifact = -1; g_release_artifact = -1;
        g_chosen_player_target = -1;
        g_target_action = ACT_USE_WEAPON;
        g_do_heal = 0; g_do_skip = 0; g_do_ultimate = 0;
        pthread_mutex_unlock(&g_input_mutex);
        turn_count++;
    }
    return nullptr;
}

// Arbiter sends SIGTERM during shutdown.
static void on_sigterm(int) { if (shm) shm->game_state = GAME_QUIT; }

/* Main UI colours. */
static const sf::Color C_VOID    {  6,  4,  8, 255};
static const sf::Color C_PANEL   { 12,  6,  9, 230};
static const sf::Color C_CRIMSON {178, 18, 28, 255};
static const sf::Color C_BLOOD   {120,  8, 16, 255};
static const sf::Color C_EMBER   {220, 80, 30, 255};
static const sf::Color C_GOLD    {200,160, 60, 255};
static const sf::Color C_ASH     {140,120,130, 255};
static const sf::Color C_GHOST   {220,210,215, 255};
static const sf::Color C_GREEN   { 40,180, 60, 255};
static const sf::Color C_BLUE    { 60,140,230, 255};
static const sf::Color C_PURPLE  {170, 70,210, 255};
static const sf::Color C_TRANS   {  0,  0,  0,   0};

static sf::Color lerp(sf::Color a, sf::Color b, float t) {
    auto lc = [](sf::Uint8 x, sf::Uint8 y, float tt) -> sf::Uint8 {
        return (sf::Uint8)(x + (y - x) * tt);
    };
    return { lc(a.r,b.r,t), lc(a.g,b.g,t), lc(a.b,b.b,t), lc(a.a,b.a,t) };
}

/* Small drawing helpers used throughout the SFML loop. */
static void draw_bar(sf::RenderWindow& win, float x, float y,
                     float w, float h, float ratio,
                     sf::Color fill, sf::Color bg = {30,10,10,200}) {
    sf::RectangleShape rb({w, h});
    rb.setPosition(x, y); rb.setFillColor(bg);
    win.draw(rb);
    if (ratio > 0) {
        sf::RectangleShape rf({w * std::min(ratio, 1.f), h});
        rf.setPosition(x, y); rf.setFillColor(fill);
        win.draw(rf);
    }
    sf::RectangleShape border({w, h});
    border.setPosition(x, y);
    border.setFillColor(C_TRANS);
    border.setOutlineThickness(1.f);
    border.setOutlineColor({80, 40, 40, 180});
    win.draw(border);
}

static void draw_panel(sf::RenderWindow& win, float x, float y,
                       float w, float h, sf::Color outline = C_BLOOD,
                       sf::Color fill = C_PANEL) {
    sf::RectangleShape r({w, h});
    r.setPosition(x, y);
    r.setFillColor(fill);
    r.setOutlineThickness(1.f);
    r.setOutlineColor(outline);
    win.draw(r);
}

static void draw_text(sf::RenderWindow& win, sf::Font& fn,
                      const std::string& s, float x, float y,
                      unsigned size, sf::Color color,
                      bool bold = false, float spacing = 1.f) {
    sf::Text t;
    t.setFont(fn); t.setString(s);
    t.setCharacterSize(size); t.setFillColor(color);
    if (bold)            t.setStyle(sf::Text::Bold);
    if (spacing != 1.f)  t.setLetterSpacing(spacing);
    t.setPosition(x, y);
    win.draw(t);
}

static void draw_text_centered(sf::RenderWindow& win, sf::Font& fn,
                               const std::string& s, float cx, float cy,
                               unsigned size, sf::Color color,
                               bool bold = false, float spacing = 1.f) {
    sf::Text t;
    t.setFont(fn); t.setString(s);
    t.setCharacterSize(size); t.setFillColor(color);
    if (bold)            t.setStyle(sf::Text::Bold);
    if (spacing != 1.f)  t.setLetterSpacing(spacing);
    auto b = t.getLocalBounds();
    t.setOrigin(b.left + b.width/2.f, b.top + b.height/2.f);
    t.setPosition(cx, cy);
    win.draw(t);
}

/* Draw a small letter-circle for artifacts/status markers. */
static void draw_icon_circle(sf::RenderWindow& win, sf::Font& fn,
                             float cx, float cy, float radius,
                             const std::string& letter,
                             sf::Color fill, sf::Color border,
                             sf::Color text_color) {
    sf::CircleShape c(radius);
    c.setOrigin(radius, radius);
    c.setPosition(cx, cy);
    c.setFillColor(fill);
    c.setOutlineThickness(1.5f);
    c.setOutlineColor(border);
    win.draw(c);
    draw_text_centered(win, fn, letter, cx, cy - 1.f,
                       (unsigned)(radius * 1.2f), text_color, true);
}

static const ItemDef* item_for_damage(int dmg) {
    for (int i = 0; i < ITEM_TABLE_SIZE; i++) {
        const ItemDef& def = ITEM_TABLE[i];
        if (def.id == 1 || def.id == 2) continue;
        if (def.dmg_bonus == dmg) return &def;
    }
    return nullptr;
}

int main() {
    /* Signals from the arbiter: quit and stun notification. */
    struct sigaction sa{}; sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_sigterm; sigaction(SIGTERM, &sa, nullptr);
    sa.sa_handler = hip_sigusr1; sigaction(SIGUSR1, &sa, nullptr);

    /* Attach to the arbiter's shared memory. */
    shm = attach_shm();
    if (!shm) { fprintf(stderr, "[UI] cannot attach shm\n"); return 1; }

    const char* count_env = getenv("CHRONO_HIP_COUNT");
    const char* id_env    = getenv("CHRONO_HIP_ID");
    int shared_count = shm->human_process_count > 0 ? shm->human_process_count : 1;
    g_hip_count = count_env ? atoi(count_env) : shared_count;
    g_hip_count = clamp_int(g_hip_count, 1, MAX_HUMAN_PROCS);
    g_hip_id = id_env ? atoi(id_env) : 0;
    g_hip_id = clamp_int(g_hip_id, 0, g_hip_count - 1);

    /* Main game window. */
    static const unsigned WIN_W = 1000, WIN_H = 680;
    std::string windowTitle = "Chrono Rift";
    if (g_hip_count > 1) {
        windowTitle += " - Local P" + std::to_string(g_hip_id + 1);
    }
    sf::RenderWindow win(sf::VideoMode(WIN_W, WIN_H),
                         windowTitle,
                         sf::Style::Titlebar | sf::Style::Close);
    win.setFramerateLimit(60);

    /* Fonts and textures are optional; simple shapes/text are used as fallback. */
    sf::Font fDisplay, fBody;
    bool hasFD = fDisplay.loadFromFile("assets/fonts/cinzel.ttf");
    bool hasFB = fBody.loadFromFile("assets/fonts/rajdhani.ttf");
    if (!hasFD) fDisplay = fBody;
    if (!hasFB) fBody = fDisplay;

    sf::Texture texBridge, texEnemy, texP[4];
    bool hasBridge = texBridge.loadFromFile("assets/sprites/bridge.png");
    bool hasEnemy  = texEnemy.loadFromFile("assets/sprites/enemy.png");
    bool hasP[4];
    for (int i = 0; i < 4; i++) {
        hasP[i] = texP[i].loadFromFile("assets/sprites/player" +
                                       std::to_string(i+1) + ".png");
        if (hasP[i]) texP[i].setSmooth(false);
    }
    if (hasBridge) texBridge.setSmooth(false);
    if (hasEnemy)  texEnemy.setSmooth(false);

    /* Spawn one thread for each player controlled by this HIP process. */
    pthread_t threads[MAX_PLAYERS]{};
    bool threadStarted[MAX_PLAYERS] = {false};
    int ownedThreads = 0;
    for (int i = 0; i < shm->active_players; i++) {
        if (!owns_player(i)) continue;
        int* a = (int*)malloc(sizeof(int)); *a = i;
        pthread_create(&threads[i], nullptr, player_thread, a);
        threadStarted[i] = true;
        ownedThreads++;
    }
    if (ownedThreads == 0) {
        fprintf(stderr, "[UI] HIP %d owns no active players\n", g_hip_id + 1);
        munmap(shm, sizeof(SharedState));
        return 1;
    }

    pthread_t renderThread{};
    pthread_create(&renderThread, nullptr, render_observer_thread, nullptr);

    /*
       LAYOUT (fixed regions, no overlaps)
    */
    const float TOP_H        = 56.f;                          /* top bar */
    const float ACTION_H     = 116.f;                         /* action bar */
    const float LEFT_W       = 220.f;                         /* combat log */
    const float RIGHT_W      = 0.f;                           /* compact dashboard is in stats band */
    const float ARENA_X      = LEFT_W;
    const float ARENA_Y      = TOP_H;
    const float ARENA_W      = WIN_W - LEFT_W - RIGHT_W;
    const float ARENA_H      = WIN_H - TOP_H - ACTION_H - 190.f; /* 190 = stats */
    const float STATS_Y      = ARENA_Y + ARENA_H;
    const float STATS_H      = 190.f;
    const float ACTION_Y     = WIN_H - ACTION_H;
    const float MID_X        = ARENA_X + ARENA_W / 2.f;
    const float BRIDGE_W     = 90.f;

    /* arena player/enemy slot centers */
    auto player_pos = [&](int i) -> sf::Vector2f {
        int col = i % 2, row = i / 2;
        float x = ARENA_X + 50.f + col * 130.f;
        float y = ARENA_Y + 30.f + row * 120.f;
        return {x, y};
    };
    auto enemy_pos = [&](int i) -> sf::Vector2f {
        int col = i % 3, row = i / 3;
        float x = MID_X + BRIDGE_W/2.f + 20.f + col * 100.f;
        float y = ARENA_Y + 20.f + row * 100.f;
        return {x, y};
    };

    /* ── bridge sprite (vertical, between teams) ── */
    sf::Sprite bridgeSprite;
    if (hasBridge) {
        bridgeSprite.setTexture(texBridge);
        auto sz = texBridge.getSize();
        float sx = BRIDGE_W / (float)sz.x;
        float sy = ARENA_H  / (float)sz.y;
        bridgeSprite.setScale(sx, sy);
        bridgeSprite.setPosition(MID_X - BRIDGE_W/2.f, ARENA_Y);
    }

    /* ── arena background tints ── */
    sf::RectangleShape playerSide({MID_X - ARENA_X - BRIDGE_W/2.f, ARENA_H});
    playerSide.setPosition(ARENA_X, ARENA_Y);
    playerSide.setFillColor({10, 16, 26, 80});

    sf::RectangleShape enemySide({MID_X + ARENA_W/2.f - (MID_X + BRIDGE_W/2.f),
                                  ARENA_H});
    enemySide.setPosition(MID_X + BRIDGE_W/2.f, ARENA_Y);
    enemySide.setFillColor({30, 10, 14, 80});

    /* ── hex grid backdrop in arena only ── */
    sf::VertexArray hexGrid(sf::Lines);
    {
        const float hs = 38.f;
        const float dx = hs * 1.732f;
        const float dy = hs * 1.5f;
        for (float row = -1; ARENA_Y + row*dy < ARENA_Y + ARENA_H + dy; row++)
            for (float col = -1; ARENA_X + col*dx < ARENA_X + ARENA_W + dx; col++) {
                float cx = ARENA_X + col*dx + ((int)row % 2) * dx*0.5f;
                float cy = ARENA_Y + row*dy;
                if (cx < ARENA_X-hs || cx > ARENA_X+ARENA_W+hs) continue;
                if (cy < ARENA_Y-hs || cy > ARENA_Y+ARENA_H+hs) continue;
                for (int e = 0; e < 6; e++) {
                    float a1 = e * 60.f * 3.14159f / 180.f;
                    float a2 = (e+1) * 60.f * 3.14159f / 180.f;
                    sf::Color hc = {60, 14, 18, 14};
                    hexGrid.append({{cx + hs*std::cos(a1), cy + hs*std::sin(a1)}, hc});
                    hexGrid.append({{cx + hs*std::cos(a2), cy + hs*std::sin(a2)}, hc});
                }
            }
    }

    /* ── UI button helper ── */
    struct UiBtn {
        sf::RectangleShape shape;
        sf::Text           label;
        float              hoverT = 0.f;
        int                entity_id = -1;
        bool               enabled = true;
        bool contains(sf::Vector2f p) const {
            return enabled && shape.getGlobalBounds().contains(p);
        }
    };
    auto makeBtn = [&](const std::string& txt, float x, float y,
                       float w, float h, sf::Color accent) -> UiBtn {
        UiBtn b;
        b.shape.setSize({w, h}); b.shape.setPosition(x, y);
        b.shape.setFillColor({18, 12, 16, 230});
        b.shape.setOutlineThickness(1.5f);
        b.shape.setOutlineColor(accent);
        b.label.setFont(fDisplay); b.label.setString(txt);
        b.label.setCharacterSize(h < 20.f ? 10 : 13); b.label.setFillColor(C_GHOST);
        b.label.setLetterSpacing(1.1f);
        auto lb = b.label.getLocalBounds();
        b.label.setOrigin(lb.left + lb.width/2.f, lb.top + lb.height/2.f);
        b.label.setPosition(x + w/2.f, y + h/2.f);
        return b;
    };
    auto disableBtn = [&](UiBtn& b) {
        b.enabled = false;
        b.shape.setFillColor({18, 12, 16, 120});
        b.shape.setOutlineColor({80, 70, 75, 130});
        b.label.setFillColor(C_ASH);
    };

    /* ── action band button containers (rebuilt each turn) ── */
    std::vector<UiBtn> enemyBtns, playerTargetBtns, dropBtns, storageBtns, acquireBtns, releaseBtns;

    UiBtn strikeBtn;
    UiBtn exhaustBtn;
    UiBtn weaponBtn;
    UiBtn stunBtn;
    UiBtn healBtn;
    UiBtn skipBtn;
    UiBtn quitBtn;
    UiBtn ultimateBtn;
    bool ultimateBtnBuilt = false;
    bool btnsBuilt        = false;
    int  lastTurnPid      = -1;
    int  targetMode       = ACT_USE_WEAPON;

    /* ── per-frame state ── */
    unsigned long lastSharedLogSeen = 0;
    std::string   screenEvent, deadlockEvent;
    std::deque<std::string> waitForLines;
    float         screenEventTimer = 0.f, deadlockTimer = 0.f;
    int           lastDeadlockSeen = 0;
    int           lastInventoryPid = 0;
    ShmSnapshot   snap{};
    sf::Clock     clk;
    float         totalTime = 0.f;
    sf::Clock     gameClock;
    std::vector<std::string> freshLog;

    auto find_entity = [&](const std::string& name, int& kind, int& id) -> bool {
        for (int i = 0; i < snap.active_players; i++)
            if (name == snap.players[i].name) { kind = ENT_PLAYER; id = i; return true; }
        for (int i = 0; i < snap.active_enemies; i++)
            if (name == snap.enemies[i].name) { kind = ENT_ENEMY;  id = i; return true; }
        return false;
    };

    auto entity_center = [&](int kind, int id) -> sf::Vector2f {
        sf::Vector2f p = (kind == ENT_PLAYER) ? player_pos(id) : enemy_pos(id);
        p.x += 36.f; p.y += 32.f;
        return p;
    };

    auto snapshot_has_item = [&](int pid, int item_id) -> bool {
        if (pid < 0 || pid >= snap.active_players) return false;
        for (int k = 0; k < INVENTORY_SLOTS; k++) {
            if (snap.inventory[pid][k].occupied &&
                snap.inventory[pid][k].item_id == item_id)
                return true;
        }
        return false;
    };

    auto launch_attack = [&](int fk, int fi, int tk, int ti) {
        pthread_mutex_lock(&g_anim_mutex);
        g_anim.active = true; g_anim.t = 0.f;
        g_anim.from = entity_center(fk, fi);
        g_anim.to   = entity_center(tk, ti);
        g_anim.color = (fk == ENT_PLAYER) ? C_GOLD : C_CRIMSON;
        pthread_mutex_unlock(&g_anim_mutex);
        trigger_flash(tk, ti);
    };

    auto handle_log_event = [&](const std::string& msg) {
        screenEvent      = msg;
        screenEventTimer = 2.4f;
        if (msg.find("Wait-for:") != std::string::npos) {
            std::string line = msg.substr(10);
            waitForLines.push_back(line);
            while (waitForLines.size() > 2) waitForLines.pop_front();
            deadlockTimer = 6.f;
        }
        if (msg.find("DEADLOCK") != std::string::npos) {
            deadlockEvent = msg;
            if (!waitForLines.empty()) {
                deadlockEvent = "DEADLOCK: ";
                for (size_t i = 0; i < waitForLines.size(); i++) {
                    if (i) deadlockEvent += "; ";
                    deadlockEvent += waitForLines[i];
                }
                deadlockEvent += " | " + msg;
            }
            deadlockTimer = 6.f;
        }
        if (msg.find("ULTIMATE") != std::string::npos) {
            pthread_mutex_lock(&g_ult_mutex);
            g_ult_flash = 1.f; g_ult_text_timer = 1.5f;
            pthread_mutex_unlock(&g_ult_mutex);
        }
        size_t strike = msg.find(" strikes ");
        size_t forPos = msg.rfind(" for ");
        if (strike != std::string::npos && forPos != std::string::npos &&
            forPos > strike) {
            std::string actor  = msg.substr(0, strike);
            std::string target = msg.substr(strike + 9, forPos - (strike + 9));
            int ak=-1, ai=-1, tk=-1, ti=-1;
            if (find_entity(actor, ak, ai) && find_entity(target, tk, ti))
                launch_attack(ak, ai, tk, ti);
            return;
        }
        size_t stuns = msg.find(" stuns ");
        if (stuns == std::string::npos) stuns = msg.find(" STUNS ");
        if (stuns != std::string::npos) {
            std::string target = msg.substr(stuns + 7);
            if (!target.empty() && target.back() == '!') target.pop_back();
            int tk=-1, ti=-1;
            if (find_entity(target, tk, ti)) trigger_flash(tk, ti);
        }
    };

    /*
       MAIN LOOP
       */
    while (win.isOpen() && shm->game_state == GAME_RUNNING) {
        float dt = clk.restart().asSeconds();
        totalTime += dt;

        take_snapshot(shm, snap);
        sync_shared_log(shm, lastSharedLogSeen, freshLog);
        for (const auto& m : freshLog) handle_log_event(m);
        pthread_mutex_lock(&g_turn_mutex);
        TurnEvent turn_snapshot = g_turn;
        pthread_mutex_unlock(&g_turn_mutex);
        if (snap.deadlocks_detected > lastDeadlockSeen) {
            lastDeadlockSeen = snap.deadlocks_detected;
            if (deadlockEvent.empty())
                deadlockEvent = "DEADLOCK detected - resolver released resources";
            deadlockTimer = 4.5f;
            screenEvent = deadlockEvent;
            screenEventTimer = 2.4f;
        }
        if (turn_snapshot.active && turn_snapshot.player_id >= 0) {
            lastInventoryPid = turn_snapshot.player_id;
        } else if (snap.current_turn_kind == ENT_PLAYER && snap.current_turn_id >= 0) {
            lastInventoryPid = snap.current_turn_id;
        }

        if (screenEventTimer > 0.f) screenEventTimer = std::max(0.f, screenEventTimer - dt);
        if (deadlockTimer    > 0.f) deadlockTimer    = std::max(0.f, deadlockTimer    - dt);
        pthread_mutex_lock(&g_ult_mutex);
        if (g_ult_flash      > 0.f) g_ult_flash      = std::max(0.f, g_ult_flash      - dt * 1.5f);
        if (g_ult_text_timer > 0.f) g_ult_text_timer = std::max(0.f, g_ult_text_timer - dt);
        float ult_flash_snapshot = g_ult_flash;
        float ult_text_snapshot = g_ult_text_timer;
        pthread_mutex_unlock(&g_ult_mutex);

        /* ── events ── */
        sf::Event ev;
        while (win.pollEvent(ev)) {
            if (ev.type == sf::Event::Closed) {
                ui_log_shared("[UI] exiting: window closed");
                pthread_mutex_lock(&g_input_mutex);
                g_do_quit = 1;
                pthread_mutex_unlock(&g_input_mutex);
                request_quit_from_ui();
                win.close(); break;
            }
            if (ev.type == sf::Event::KeyPressed &&
                ev.key.code == sf::Keyboard::Escape) {
                ui_log_shared("[UI] exiting: Escape pressed");
                pthread_mutex_lock(&g_input_mutex);
                g_do_quit = 1;
                pthread_mutex_unlock(&g_input_mutex);
                request_quit_from_ui();
                win.close(); break;
            }
            if (ev.type == sf::Event::MouseButtonReleased &&
                ev.mouseButton.button == sf::Mouse::Left) {
                sf::Vector2f mp((float)ev.mouseButton.x, (float)ev.mouseButton.y);
                if (btnsBuilt && turn_snapshot.active) {
                    int uiPid = turn_snapshot.player_id;
                    std::string uiName = (uiPid >= 0 && uiPid < snap.active_players)
                        ? snap.players[uiPid].name : "Player";
                    if (strikeBtn.contains(mp)) {
                        targetMode = ACT_STRIKE;
                        ui_log_shared("UI: " + uiName + " selected Strike; choose target");
                    }
                    if (exhaustBtn.contains(mp)) {
                        targetMode = ACT_EXHAUST;
                        ui_log_shared("UI: " + uiName + " selected Exhaust; choose target");
                    }
                    if (weaponBtn.contains(mp)) {
                        targetMode = ACT_USE_WEAPON;
                        ui_log_shared("UI: " + uiName + " selected Best Weapon; choose target");
                    }
                    if (stunBtn.contains(mp)) {
                        targetMode = ACT_STUN_SIGNAL;
                        ui_log_shared("UI: " + uiName + " selected Stun; choose target");
                    }
                    if (quitBtn.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Quit");
                        pthread_mutex_lock(&g_input_mutex);
                        g_do_quit = 1;
                        pthread_mutex_unlock(&g_input_mutex);
                    }
                    if (healBtn.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Heal");
                        pthread_mutex_lock(&g_input_mutex);
                        g_do_heal = 1;
                        pthread_mutex_unlock(&g_input_mutex);
                    }
                    if (skipBtn.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Skip");
                        pthread_mutex_lock(&g_input_mutex);
                        g_do_skip = 1;
                        pthread_mutex_unlock(&g_input_mutex);
                    }
                    if (ultimateBtnBuilt && ultimateBtn.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Ultimate");
                        pthread_mutex_lock(&g_input_mutex);
                        g_do_ultimate = 1;
                        pthread_mutex_unlock(&g_input_mutex);
                    }
                    for (auto& b : dropBtns) if (b.contains(mp)) {
                        std::string item = "drop";
                        if (b.entity_id >= 0 && b.entity_id < MAX_DROPS &&
                            snap.drops[b.entity_id].active) {
                            const ItemDef* def = find_item(snap.drops[b.entity_id].item_id);
                            if (def) item = def->name;
                        }
                        ui_log_shared("UI: " + uiName + " selected drop " + item);
                        pthread_mutex_lock(&g_input_mutex);
                        g_chosen_drop = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);
                        break;
                    }
                    for (auto& b : storageBtns) if (b.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Swap In storage " +
                                      std::to_string(b.entity_id));
                        pthread_mutex_lock(&g_input_mutex);
                        g_chosen_storage = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);
                        break;
                    }
                    for (auto& b : acquireBtns) if (b.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Get " +
                                      std::string(short_artifact_name(b.entity_id)));
                        pthread_mutex_lock(&g_input_mutex);
                        g_acquire_artifact = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);
                        break;
                    }
                    for (auto& b : releaseBtns) if (b.contains(mp)) {
                        ui_log_shared("UI: " + uiName + " clicked Release " +
                                      std::string(short_artifact_name(b.entity_id)));
                        pthread_mutex_lock(&g_input_mutex);
                        g_release_artifact = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);
                        break;
                    }
                    for (auto& b : playerTargetBtns) if (b.contains(mp)) {
                        pthread_mutex_lock(&g_input_mutex);
                        g_target_action = targetMode;
                        g_chosen_player_target = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);

                        std::string targetName = (b.entity_id >= 0 &&
                                                b.entity_id < snap.active_players)
                            ? snap.players[b.entity_id].name
                            : "Player";

                        ui_log_shared("UI: " + uiName + " clicked " +
                                    std::string(action_label(targetMode)) +
                                    " on " + targetName);

                        pthread_mutex_lock(&g_anim_mutex);
                        int pid2 = turn_snapshot.player_id;
                        g_anim.active = true;
                        g_anim.t = 0.f;
                        g_anim.from = entity_center(ENT_PLAYER, pid2);
                        g_anim.to   = entity_center(ENT_PLAYER, b.entity_id);
                        g_anim.color = C_PURPLE;
                        pthread_mutex_unlock(&g_anim_mutex);
                        break;
                    }
                    for (auto& b : enemyBtns)   if (b.contains(mp)) {
                        pthread_mutex_lock(&g_input_mutex);
                        g_target_action = targetMode;
                        g_chosen_enemy = b.entity_id;
                        pthread_mutex_unlock(&g_input_mutex);
                        std::string targetName = (b.entity_id >= 0 &&
                                                  b.entity_id < snap.active_enemies)
                            ? snap.enemies[b.entity_id].name : "Enemy";
                        ui_log_shared("UI: " + uiName + " clicked " +
                                      std::string(action_label(targetMode)) +
                                      " on " + targetName);
                        pthread_mutex_lock(&g_anim_mutex);
                        int pid2 = turn_snapshot.player_id;
                        g_anim.active = true; g_anim.t = 0.f;
                        g_anim.from = entity_center(ENT_PLAYER, pid2);
                        g_anim.to   = entity_center(ENT_ENEMY,  b.entity_id);
                        g_anim.color = C_GOLD;
                        pthread_mutex_unlock(&g_anim_mutex);
                        break;
                    }
                }
            }
        }
        if (!win.isOpen()) break;

        /* ── rebuild action band buttons whenever turn becomes active ── */
        {
            if (turn_snapshot.active) {
                if (!btnsBuilt || turn_snapshot.player_id != lastTurnPid) {
                    lastTurnPid = turn_snapshot.player_id;
                    btnsBuilt   = true;
                    targetMode = ACT_USE_WEAPON;
                    enemyBtns.clear();
                    playerTargetBtns.clear();
                    dropBtns.clear();
                    storageBtns.clear();
                    acquireBtns.clear();
                    releaseBtns.clear();
                    ultimateBtnBuilt = false;
                    int pid2 = turn_snapshot.player_id;

                    /* COLUMN 1 — utility (HEAL/SKIP/QUIT/ULTIMATE) */
                    const float bh = 22.f, bw = 82.f, gx = 5.f, gy = 4.f;
                    float ux = LEFT_W + 10.f;
                    float uy = ACTION_Y + 28.f;
                    strikeBtn  = makeBtn("STRIKE", ux,                uy, bw, bh, C_CRIMSON);
                    exhaustBtn = makeBtn("EXHAUST", ux + (bw+gx),     uy, bw, bh, C_BLUE);
                    weaponBtn  = makeBtn("BEST WEAP", ux + 2*(bw+gx), uy, bw, bh, C_GOLD);
                    stunBtn    = makeBtn("STUN 3S", ux + 3*(bw+gx),   uy, bw, bh, C_PURPLE);
                    if (inv_best_weapon_slot(shm, pid2) < 0) {
                        weaponBtn.label.setString("NO WEAPON");
                        disableBtn(weaponBtn);
                    }

                    healBtn = makeBtn("HEAL", ux,                 uy + bh + gy, bw, bh, C_GREEN);
                    skipBtn = makeBtn("SKIP", ux + (bw+gx),       uy + bh + gy, bw, bh, C_ASH);
                    ultimateBtn = makeBtn("ULTIMATE",
                                          ux + 2*(bw+gx), uy + bh + gy,
                                          bw, bh, C_PURPLE);
                    ultimateBtnBuilt = true;
                    quitBtn = makeBtn("QUIT", ux + 3*(bw+gx),     uy + bh + gy, bw, bh, C_BLOOD);

                    bool ultimateReady =
                        snap.players[pid2].holds_artifact[ART_SOLAR] &&
                        snap.players[pid2].holds_artifact[ART_LUNAR] &&
                        snapshot_has_item(pid2, 1) &&
                        snapshot_has_item(pid2, 2) &&
                        snap.players[pid2].ultimate_cooldown <= 0;
                    if (ultimateReady) {
                        ultimateBtn.label.setString("ULTIMATE");
                    } else {
                        ultimateBtn.label.setString("NEEDS S+L");
                        disableBtn(ultimateBtn);
                    }
                    {
                        auto lb = ultimateBtn.label.getLocalBounds();
                        ultimateBtn.label.setOrigin(lb.left + lb.width/2.f,
                                                    lb.top + lb.height/2.f);
                    }

                    /* COLUMN 2 — artifact actions */
                    float ax = ux + 4*(bw+gx) + 10.f;
                    int   artRow = 0;
                    for (int a = 0; a < ARTIFACT_COUNT; a++) {
                        if (!snap.artifact_active[a]) continue;
                        UiBtn b;
                        if (snap.players[pid2].holds_artifact[a]) {
                            b = makeBtn(std::string("REL ") + short_artifact_name(a),
                                        ax, uy + artRow*(bh+gy), 78.f, bh, C_GOLD);
                            b.entity_id = a; releaseBtns.push_back(b);
                        } else {
                            b = makeBtn(std::string("GET ") + short_artifact_name(a),
                                        ax, uy + artRow*(bh+gy), 78.f, bh, C_GOLD);
                            b.entity_id = a; acquireBtns.push_back(b);
                        }
                        artRow++;
                    }

                    /* COLUMN 3 — enemy attack targets */
                    float ex0 = ax + 88.f;
                    int   slot = 0;
                    for (int i = 0; i < snap.active_enemies; i++) {
                        if (!snap.enemies[i].alive) continue;
                        int col = slot % 4, row = slot / 4;
                        float ex = ex0 + col * (70.f + gx);
                        float ey = uy  + row * (bh + gy);
                        UiBtn b = makeBtn(std::string(snap.enemies[i].name),
                                          ex, ey, 70.f, bh, C_CRIMSON);
                        b.entity_id = i;
                        enemyBtns.push_back(b);
                        slot++;
                    }

                    /* PvP human targets */
                    if (snap.pvp_enabled && g_hip_count > 1) {
                        int pvpSlot = 0;
                        float pvpY = ACTION_Y + 4.f;

                        for (int p = 0; p < snap.active_players; p++) {
                            if (!snap.players[p].alive) continue;
                            if (owns_player(p)) continue;

                            float px = ex0 + pvpSlot * (70.f + gx);
                            UiBtn b = makeBtn("PVP P" + std::to_string(p + 1),
                                              px, pvpY, 70.f, 20.f, C_PURPLE);
                            b.entity_id = p;
                            playerTargetBtns.push_back(b);
                            pvpSlot++;
                        }
                    }

                    /* DROP buttons — small row above the band */
                    int shownDrops = 0;
                    for (int d = 0; d < MAX_DROPS; d++) {
                        if (!snap.drops[d].active) continue;
                        const ItemDef* def = find_item(snap.drops[d].item_id);
                        std::string item = def ? def->name : "weapon";
                        if (item.size() > 9) item = item.substr(0, 9);
                        float dx = 188.f;
                        float dy = STATS_Y + 148.f + shownDrops * 20.f;
                        UiBtn b = makeBtn("PICK " + item, dx, dy, 128.f, 18.f, C_BLUE);
                        b.entity_id = d;
                        dropBtns.push_back(b);
                        shownDrops++;
                    }
                    for (int sslot = 0; sslot < STORAGE_SLOTS; sslot++) {
                        const InvSlot& sl = snap.storage[pid2][sslot];
                        if (!sl.occupied || sl.span_start != sslot) continue;
                        float gridX = 12.f + (float)(sslot % 20) * 15.5f;
                        float gridY = STATS_Y + 116.f;
                        UiBtn b = makeBtn("", gridX, gridY, 14.5f, 15.f, C_PURPLE);
                        b.label.setString("");
                        b.entity_id = sslot;
                        storageBtns.push_back(b);
                    }

                    int shownStorage = 0;
                    for (int sslot = 0; sslot < STORAGE_SLOTS && shownStorage < 2; sslot++) {
                        const InvSlot& sl = snap.storage[pid2][sslot];
                        if (!sl.occupied || sl.span_start != sslot) continue;
                        const ItemDef* def = find_item(sl.item_id);
                        std::string item = def ? def->name : "item";
                        if (item.size() > 9) item = item.substr(0, 9);
                        float sx = 188.f;
                        float sy = STATS_Y + 132.f + shownStorage * 20.f;
                        UiBtn b = makeBtn("SWAP " + item, sx, sy, 128.f, 18.f, C_PURPLE);
                        b.entity_id = sslot;
                        storageBtns.push_back(b);
                        shownStorage++;
                    }
                }
            } else {
                btnsBuilt = false; lastTurnPid = -1;
                ultimateBtnBuilt = false;
                targetMode = ACT_USE_WEAPON;
            }
        }

        /* ── update animations ── */
        {
            pthread_mutex_lock(&g_anim_mutex);
            if (g_anim.active) {
                g_anim.t += dt * 1.4f;
                if (g_anim.t >= 1.f) g_anim.active = false;
            }
            pthread_mutex_unlock(&g_anim_mutex);
        }
        {
            pthread_mutex_lock(&g_flash_mutex);
            if (g_flash.timer > 0) g_flash.timer = std::max(0.f, g_flash.timer - dt);
            pthread_mutex_unlock(&g_flash_mutex);
        }

        /* ── hover anim ── */
        sf::Vector2f mouse = win.mapPixelToCoords(sf::Mouse::getPosition(win));
        auto animBtn = [&](UiBtn& b, sf::Color accent) {
            if (!b.enabled) return;
            bool h = b.contains(mouse);
            b.hoverT += ((h ? 1.f : 0.f) - b.hoverT) * std::min(1.f, dt * 9.f);
            b.shape.setFillColor(lerp({18,12,16,230}, {44,28,32,240}, b.hoverT));
            b.shape.setOutlineColor(lerp(accent, C_GHOST, b.hoverT * 0.35f));
        };
        if (btnsBuilt && turn_snapshot.active) {
            animBtn(strikeBtn, C_CRIMSON); animBtn(exhaustBtn, C_BLUE);
            animBtn(weaponBtn, C_GOLD); animBtn(stunBtn, C_PURPLE);
            animBtn(healBtn, C_GREEN); animBtn(skipBtn, C_ASH); animBtn(quitBtn, C_BLOOD);
            if (ultimateBtnBuilt) animBtn(ultimateBtn, C_PURPLE);
            for (auto& b : enemyBtns)   animBtn(b, C_CRIMSON);
            for (auto& b : playerTargetBtns) animBtn(b, C_PURPLE);
            for (auto& b : dropBtns)    animBtn(b, C_BLUE);
            for (auto& b : storageBtns) animBtn(b, C_PURPLE);

            for (auto& b : acquireBtns) animBtn(b, C_GOLD);
            for (auto& b : releaseBtns) animBtn(b, C_GOLD);
        }

        /*
           DRAW
        */
        win.clear(C_VOID);

        /* ── background gradient ── */
        sf::VertexArray bgq(sf::Quads, 4);
        bgq[0] = {{0, 0},                    C_VOID};
        bgq[1] = {{(float)WIN_W, 0},         {16, 6, 10, 255}};
        bgq[2] = {{(float)WIN_W, (float)WIN_H}, {12, 4, 8, 255}};
        bgq[3] = {{0, (float)WIN_H},         C_VOID};
        win.draw(bgq);

        /*
           1. TOP BAR
        */
        draw_panel(win, 0, 0, WIN_W, TOP_H, C_BLOOD, {10, 5, 8, 240});

        /* title (left) */
        draw_text(win, fDisplay, "CHRONO RIFT", 14.f, 8.f, 22, C_CRIMSON, true, 1.4f);

        if (snap.pvp_enabled) {
            draw_text(win, fBody,
                    "PVP MODE | This window controls: " +
                    controlled_players_label(snap.active_players),
                    16.f, 34.f, 11, C_GOLD, true);
        } else if (snap.human_process_count > 1) {
            draw_text(win, fBody,
                    "MULTIPLAYER | This window controls: " +
                    controlled_players_label(snap.active_players),
                    16.f, 34.f, 11, C_GOLD, true);
        } else {
            draw_text(win, fBody,
                    "Tactical Combat Simulator",
                    16.f, 34.f, 11, C_ASH);
        }
        /* turn banner (centre) */
        {
            std::string tt = "— WAITING —";
            sf::Color   tc = C_ASH;
            if (snap.current_turn_kind == ENT_PLAYER &&
                snap.current_turn_id   >= 0 &&
                snap.current_turn_id   <  snap.active_players) {
                tt = std::string(snap.players[snap.current_turn_id].name) + "'S TURN";
                tc = C_GOLD;
            } else if (snap.current_turn_kind == ENT_ENEMY &&
                       snap.current_turn_id   >= 0 &&
                       snap.current_turn_id   <  snap.active_enemies) {
                tt = std::string(snap.enemies[snap.current_turn_id].name) + "'S TURN";
                tc = C_CRIMSON;
            }
            float bx = WIN_W/2.f - 180.f;
            sf::RectangleShape banner({360.f, 40.f});
            banner.setPosition(bx, 8.f);
            banner.setFillColor({14, 6, 8, 220});
            banner.setOutlineThickness(2.f);
            banner.setOutlineColor(tc);
            win.draw(banner);

            float pulse = 0.4f + 0.6f * std::sin(totalTime * 4.f);
            sf::RectangleShape glow({356.f, 36.f});
            glow.setPosition(bx + 2.f, 10.f);
            glow.setFillColor({tc.r, tc.g, tc.b, (sf::Uint8)(20 + 30 * pulse)});
            win.draw(glow);

            draw_text_centered(win, fDisplay, tt, WIN_W/2.f, 22.f, 16, tc, true, 1.6f);

            /* stamina sub-line */
            if (snap.current_turn_kind == ENT_PLAYER &&
                snap.current_turn_id >= 0 && snap.current_turn_id < snap.active_players) {
                Entity& e = snap.players[snap.current_turn_id];
                draw_text_centered(win, fBody,
                    "Stamina " + std::to_string(e.stamina) + "/" + std::to_string(e.stamina_max),
                    WIN_W/2.f, 40.f, 11, C_ASH);
            } else if (snap.current_turn_kind == ENT_ENEMY &&
                       snap.current_turn_id >= 0 && snap.current_turn_id < snap.active_enemies) {
                Entity& e = snap.enemies[snap.current_turn_id];
                draw_text_centered(win, fBody,
                    "Stamina " + std::to_string(e.stamina) + "/" + std::to_string(e.stamina_max),
                    WIN_W/2.f, 40.f, 11, C_ASH);
            }
        }

        /* kills + game-time + artifact icons (right) */
        {
            float rx = WIN_W - 290.f;
            draw_text(win, fBody, "KILLS",  rx,        12.f, 10, C_ASH);
            draw_text(win, fDisplay,
                      std::to_string(snap.enemies_killed) + " / 10",
                      rx, 24.f, 16, C_EMBER, true);

            int gs = (int)gameClock.getElapsedTime().asSeconds();
            char tbuf[16]; snprintf(tbuf, 16, "%02d:%02d", gs/60, gs%60);
            draw_text(win, fBody, "TIME", rx + 70.f, 12.f, 10, C_ASH);
            draw_text(win, fDisplay, tbuf, rx + 70.f, 24.f, 16, C_GHOST, true);

            /* artifact icons (S / L / E) */
            float ix = rx + 145.f, iy = 28.f;
            const char* lbls[3] = {"S", "L", "E"};
            sf::Color cols[3]   = {C_GOLD, C_BLUE, C_PURPLE};
            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                bool active = snap.artifact_active[a];
                sf::Color fill   = active ? sf::Color{cols[a].r, cols[a].g, cols[a].b, 90}
                                          : sf::Color{50, 30, 40, 120};
                sf::Color border = active ? cols[a] : sf::Color{80, 60, 70, 180};
                sf::Color txtc   = active ? cols[a] : C_ASH;
                draw_icon_circle(win, fDisplay, ix + a * 30.f, iy, 12.f,
                                 lbls[a], fill, border, txtc);
            }
        }

        /*
           2. COMBAT LOG (LEFT)
        */
        draw_panel(win, 0, TOP_H, LEFT_W, WIN_H - TOP_H - ACTION_H, C_BLOOD);
        {
            float lx = 8.f, ly = TOP_H + 6.f;
            sf::RectangleShape hdr({LEFT_W - 16.f, 22.f});
            hdr.setPosition(lx, ly);
            hdr.setFillColor({40, 8, 12, 230});
            win.draw(hdr);
            draw_text(win, fDisplay, "COMBAT LOG", lx + 8.f, ly + 4.f,
                      12, C_GOLD, true, 1.6f);

            pthread_mutex_lock(&g_log_mutex);
            int   maxLines = (int)((WIN_H - TOP_H - ACTION_H - 36.f) / 16.f);
            float ely      = ly + 28.f;
            int   shown    = std::min((int)g_log_lines.size(), maxLines);
            for (int li = 0; li < shown; li++) {
                const std::string& s = g_log_lines[li];
                sf::Color col = C_GHOST;
                if      (s.find("strikes")!=std::string::npos ||
                         s.find("damage") !=std::string::npos)   col = {220, 90, 90, 255};
                else if (s.find("heal")   !=std::string::npos)   col = {80, 200, 100, 255};
                else if (s.find("drop")   !=std::string::npos ||
                         s.find("picks")  !=std::string::npos ||
                         s.find("acquired")!=std::string::npos)  col = {220, 180, 80, 255};
                else if (s.find("Turn:")  !=std::string::npos ||
                         s.find("turn")   !=std::string::npos)   col = {120, 180, 220, 255};
                else if (s.find("DEADLOCK")!=std::string::npos ||
                         s.find("resolved")!=std::string::npos)  col = {220, 120, 220, 255};
                else if (s.find("ULTIMATE")!=std::string::npos ||
                         s.find("STUN")   !=std::string::npos ||
                         s.find("STUNS")  !=std::string::npos)   col = {200, 150, 255, 255};
                float age = (float)li / (float)std::max(shown, 1);
                col.a = (sf::Uint8)(255 * (1.f - age * 0.45f));
                std::string line = s;
                if (line.size() > 30) line = line.substr(0, 28) + "..";
                draw_text(win, fBody, "> " + line, lx + 8.f,
                          ely + li * 16.f, 10, col);
            }
            pthread_mutex_unlock(&g_log_mutex);
        }

        /*
           3. ARENA
        */
        win.draw(playerSide);
        win.draw(enemySide);
        win.draw(hexGrid);
        if (hasBridge) win.draw(bridgeSprite);

        /* team labels */
        draw_text(win, fDisplay, "YOUR PARTY", ARENA_X + 12.f, ARENA_Y + 6.f,
                  12, C_GOLD, true, 1.4f);
        draw_text(win, fDisplay, "ENEMIES",
                  MID_X + BRIDGE_W/2.f + 14.f, ARENA_Y + 6.f,
                  12, C_GOLD, true, 1.4f);

        /* ── PLAYER SPRITES ── */
        for (int i = 0; i < snap.active_players; i++) {
            const Entity& p = snap.players[i];
            sf::Vector2f pos = player_pos(i);

            /* flash tint */
            sf::Color tint = sf::Color::White;
            {
                pthread_mutex_lock(&g_flash_mutex);
                if (g_flash.kind == ENT_PLAYER && g_flash.id == i &&
                    g_flash.timer > 0)
                    tint = {255, 80, 80, 255};
                pthread_mutex_unlock(&g_flash_mutex);
            }
            if (!p.alive) tint = {80, 70, 70, 120};

            /* glow if active turn */
            bool activeTurn = (snap.current_turn_kind == ENT_PLAYER &&
                               snap.current_turn_id == i);
            if (activeTurn) {
                float pulse = 0.5f + 0.5f * std::sin(totalTime * 5.f);
                sf::CircleShape glow(46.f);
                glow.setOrigin(46.f, 46.f);
                glow.setPosition(pos.x + 36.f, pos.y + 36.f);
                glow.setFillColor({200, 160, 60,
                                   (sf::Uint8)(30 + 40 * pulse)});
                win.draw(glow);
            }

            int ti = std::min(i, 3);
            if (hasP[ti]) {
                sf::Sprite sp(texP[ti]);
                auto sz = texP[ti].getSize();
                float sc = std::min(72.f / (float)sz.x, 72.f / (float)sz.y);
                sp.setScale(sc, sc); sp.setColor(tint);
                sp.setPosition(pos);
                win.draw(sp);
            } else {
                sf::RectangleShape r({64.f, 72.f}); r.setPosition(pos);
                r.setFillColor(p.alive ? sf::Color{60,120,200,200}
                                       : sf::Color{50,50,50,120});
                win.draw(r);
            }

            /* name */
            draw_text_centered(win, fBody, p.name,
                               pos.x + 36.f, pos.y - 10.f, 12,
                               p.alive ? C_GOLD : C_ASH, true);

            /* HP bar */
            float hpR = std::max(0.f, std::min(1.f,
                (float)p.hp / (float)std::max(p.hp_max, 1)));
            sf::Color hpFill = (hpR < 0.3f) ? C_CRIMSON : C_GREEN;
            draw_bar(win, pos.x, pos.y + 76.f, 72.f, 6.f, hpR,
                     p.alive ? hpFill : sf::Color{60,60,60,120});
            draw_text(win, fBody, "HP " + std::to_string(p.hp) + "/" +
                      std::to_string(p.hp_max),
                      pos.x, pos.y + 84.f, 9, C_ASH);

            /* Stamina bar */
            float stR = std::max(0.f, std::min(1.f,
                (float)p.stamina / (float)std::max(p.stamina_max, 1)));
            sf::Color stColor = C_BLUE;
            if (p.alive && p.stamina >= p.stamina_max) {
                float pulse = 0.6f + 0.4f * std::sin(totalTime * 8.f);
                stColor = sf::Color((sf::Uint8)(200 + 55*pulse),
                                    (sf::Uint8)( 95 + 95*pulse),
                                    40, 255);
            } else if (!p.alive) stColor = {60,60,60,120};
            draw_bar(win, pos.x, pos.y + 96.f, 72.f, 5.f, stR, stColor);

            const ItemDef* bestDef = nullptr;
            int bestDmg = -1;
            for (int k = 0; k < INVENTORY_SLOTS; k++) {
                const InvSlot& sl = snap.inventory[i][k];
                if (!sl.occupied || sl.span_start != k) continue;
                const ItemDef* def = find_item(sl.item_id);
                if (def && def->dmg_bonus > bestDmg) {
                    bestDmg = def->dmg_bonus;
                    bestDef = def;
                }
            }
            std::string pWeapon = bestDef ? bestDef->name : "Bare Hands";
            if (pWeapon.size() > 13) pWeapon = pWeapon.substr(0, 12) + ".";
            draw_text(win, fBody, pWeapon + " dmg " +
                      std::to_string(bestDef ? bestDef->dmg_bonus : p.damage),
                      pos.x, pos.y + 103.f, 8, C_ASH);

            /* status icons (top-right of sprite): S / L / E + STUN */
            float ix = pos.x + 60.f, iy = pos.y - 4.f;
            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                if (!p.holds_artifact[a]) continue;
                const char* lbls[3] = {"S","L","E"};
                sf::Color cols[3]   = {C_GOLD, C_BLUE, C_PURPLE};
                draw_icon_circle(win, fDisplay, ix, iy, 8.f,
                                 lbls[a],
                                 {cols[a].r, cols[a].g, cols[a].b, 200},
                                 cols[a], C_GHOST);
                ix -= 18.f;
            }
            if (p.stunned_ticks > 0) {
                draw_icon_circle(win, fDisplay, pos.x + 8.f, pos.y - 4.f, 8.f,
                                 "!", {120, 60, 200, 200}, C_PURPLE, C_GHOST);
            }
        }

        /* ── ENEMY SPRITES ── */
        for (int i = 0; i < snap.active_enemies; i++) {
            const Entity& e = snap.enemies[i];
            sf::Vector2f pos = enemy_pos(i);

            sf::Color tint = sf::Color::White;
            {
                pthread_mutex_lock(&g_flash_mutex);
                if (g_flash.kind == ENT_ENEMY && g_flash.id == i &&
                    g_flash.timer > 0)
                    tint = {255, 60, 60, 255};
                pthread_mutex_unlock(&g_flash_mutex);
            }
            if (!e.alive) tint = {80, 70, 70, 80};

            bool activeTurn = (snap.current_turn_kind == ENT_ENEMY &&
                               snap.current_turn_id == i);
            if (activeTurn) {
                float pulse = 0.5f + 0.5f * std::sin(totalTime * 5.f);
                sf::CircleShape glow(40.f);
                glow.setOrigin(40.f, 40.f);
                glow.setPosition(pos.x + 31.f, pos.y + 31.f);
                glow.setFillColor({178, 18, 28, (sf::Uint8)(30 + 40 * pulse)});
                win.draw(glow);
            }

            if (hasEnemy) {
                sf::Sprite sp(texEnemy);
                auto sz = texEnemy.getSize();
                float sc = std::min(62.f / (float)sz.x, 62.f / (float)sz.y);
                sp.setScale(-sc, sc); sp.setColor(tint);
                sp.setPosition(pos.x + sz.x * sc, pos.y);
                win.draw(sp);
            } else {
                sf::RectangleShape r({58.f, 62.f}); r.setPosition(pos);
                r.setFillColor(e.alive ? sf::Color{160,20,40,200}
                                       : sf::Color{50,50,50,80});
                win.draw(r);
            }

            draw_text_centered(win, fBody, e.name,
                               pos.x + 31.f, pos.y - 10.f, 11,
                               e.alive ? C_CRIMSON : C_ASH, true);

            float hpR = std::max(0.f, std::min(1.f,
                (float)e.hp / (float)std::max(e.hp_max, 1)));
            draw_bar(win, pos.x, pos.y + 64.f, 62.f, 5.f, hpR,
                     e.alive ? C_CRIMSON : sf::Color{60,60,60,80});
            draw_text(win, fBody, "HP " + std::to_string(e.hp) + "/" +
                      std::to_string(e.hp_max),
                      pos.x, pos.y + 71.f, 8, C_ASH);

            float stR = std::max(0.f, std::min(1.f,
                (float)e.stamina / (float)std::max(e.stamina_max, 1)));
            sf::Color stColor = {180, 60, 80, 220};
            if (e.alive && e.stamina >= e.stamina_max) {
                float pulse = 0.6f + 0.4f * std::sin(totalTime * 8.f);
                stColor = sf::Color((sf::Uint8)(200 + 55*pulse),
                                    (sf::Uint8)( 95 + 95*pulse),
                                    40, 255);
            } else if (!e.alive) stColor = {60,60,60,80};
            /* stripe pattern when stunned (frozen stamina) */
            if (e.stunned_ticks > 0) {
                stColor = {120, 60, 200, 230};
            }
            draw_bar(win, pos.x, pos.y + 84.f, 62.f, 4.f, stR, stColor);

            if (e.alive) {
                const ItemDef* eWeapon = item_for_damage(e.damage);
                std::string ew = eWeapon ? eWeapon->name : "Base";
                if (ew.size() > 10) ew = ew.substr(0, 9) + ".";
                draw_text(win, fBody, ew + " dmg " + std::to_string(e.damage),
                          pos.x, pos.y + 90.f, 7, eWeapon ? C_GOLD : C_ASH);
            } else {
                draw_text(win, fBody, "DEFEATED",
                          pos.x, pos.y + 90.f, 7, C_ASH);
            }

            /* stun icon */
            if (e.stunned_ticks > 0) {
                draw_icon_circle(win, fDisplay, pos.x + 6.f, pos.y - 4.f, 8.f,
                                 "!", {120,60,200,200}, C_PURPLE, C_GHOST);
                draw_text(win, fBody, "STUN " + std::to_string(e.stunned_ticks) + "s",
                          pos.x + 12.f, pos.y - 5.f, 7, C_PURPLE, true);
            }
            /* artifact icons */
            float ix = pos.x + 50.f, iy = pos.y - 4.f;
            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                if (!e.holds_artifact[a]) continue;
                const char* lbls[3] = {"S","L","E"};
                sf::Color cols[3]   = {C_GOLD, C_BLUE, C_PURPLE};
                draw_icon_circle(win, fDisplay, ix, iy, 7.f,
                                 lbls[a],
                                 {cols[a].r, cols[a].g, cols[a].b, 200},
                                 cols[a], C_GHOST);
                ix -= 16.f;
            }
        }

        /* ── attack projectile ── */
        {
            pthread_mutex_lock(&g_anim_mutex);
            if (g_anim.active) {
                float t = g_anim.t;
                sf::Vector2f cur = g_anim.from + (g_anim.to - g_anim.from) * t;
                sf::CircleShape orb(8.f);
                orb.setOrigin(8.f, 8.f);
                orb.setPosition(cur);
                float alpha = std::sin(t * 3.14159f);
                orb.setFillColor({g_anim.color.r, g_anim.color.g, g_anim.color.b,
                                  (sf::Uint8)(220 * alpha)});
                win.draw(orb);
                for (int tr = 1; tr <= 4; tr++) {
                    float tt = std::max(0.f, t - (float)tr * 0.06f);
                    sf::Vector2f tp = g_anim.from + (g_anim.to - g_anim.from) * tt;
                    sf::CircleShape trail(5.f - tr);
                    trail.setOrigin(5.f - tr, 5.f - tr);
                    trail.setPosition(tp);
                    trail.setFillColor({g_anim.color.r, g_anim.color.g,
                                        g_anim.color.b,
                                        (sf::Uint8)(80 / tr)});
                    win.draw(trail);
                }
            }
            pthread_mutex_unlock(&g_anim_mutex);
        }

        /*
           4. STATS BAND  (between arena and action bar)
           Splits in two:  LEFT = INVENTORY (current player)
                           RIGHT = DEADLOCK / ARTIFACT WAIT GRAPH */
        draw_panel(win, 0, STATS_Y, WIN_W, STATS_H, C_BLOOD, {8, 4, 6, 240});

        const float MEM_X   = 8.f;
        const float GRAPH_X = 344.f;
        const float GRAPH_W = 344.f;
        const float OS_X    = 700.f;
        const float OS_W    = WIN_W - OS_X - 8.f;

        sf::RectangleShape sb_div1({1.f, STATS_H - 16.f});
        sb_div1.setPosition(GRAPH_X - 8.f, STATS_Y + 8.f);
        sb_div1.setFillColor({80, 30, 40, 200});
        win.draw(sb_div1);

        sf::RectangleShape sb_div2({1.f, STATS_H - 16.f});
        sb_div2.setPosition(OS_X - 8.f, STATS_Y + 8.f);
        sb_div2.setFillColor({80, 30, 40, 200});
        win.draw(sb_div2);

        /*LEFT: INVENTORY GRID*/
        {
            int viewPid = std::max(0, std::min(lastInventoryPid,
                                               snap.active_players - 1));
            float ix = MEM_X, iy = STATS_Y + 8.f;

            /* header */
            std::string invHdr = std::string("MEMORY / INVENTORY - ") +
                                 std::string(snap.players[viewPid].name);
            draw_text(win, fDisplay, invHdr, ix, iy, 12, C_GOLD, true, 1.4f);

            /* 20 slots: 10 cols x 2 rows */
            const int   IC_COLS = 10;
            const float IC_W    = 29.f, IC_H = 19.f, IC_GAP = 2.f;
            float gx0 = ix + 4.f, gy0 = iy + 22.f;

            /* per item color (deterministic by id) */
            auto item_color = [](int id) -> sf::Color {
                static sf::Color t[10] = {
                    {120, 80, 30,255},  /* 1 Solar Core */
                    { 30, 80,160,255},  /* 2 Lunar Blade */
                    {160, 80, 60,255},  /* 3 Iron Halberd */
                    { 80,140, 60,255},  /* 4 Venom Dagger */
                    {200,160, 30,255},  /* 5 Thunderstaff */
                    { 70, 50, 50,255},  /* 6 Obsidian Axe */
                    { 60,140,180,255},  /* 7 Frostbow */
                    {140, 90, 50,255},  /* 8 Splinter Stick */
                    {120,120,120,255},
                    {120,120,120,255}
                };
                int idx = (id >= 1 && id <= 8) ? id - 1 : 8;
                return t[idx];
            };

        
            int used = 0;
            int largest_free = 0, run = 0;
            std::string invLine = "Inv: ";
            for (int k = 0; k < INVENTORY_SLOTS; k++) {
                int col = k % IC_COLS, row = k / IC_COLS;
                float sx = gx0 + col * (IC_W + IC_GAP);
                float sy = gy0 + row * (IC_H + IC_GAP);
                const InvSlot& sl = snap.inventory[viewPid][k];
                if (sl.occupied) {
                    used++;
                    if (run > largest_free) largest_free = run;
                    run = 0;
                    sf::RectangleShape rs({IC_W, IC_H});
                    rs.setPosition(sx, sy);
                    rs.setFillColor(item_color(sl.item_id));
                    rs.setOutlineThickness(1.f);
                    rs.setOutlineColor({20, 10, 14, 255});
                    win.draw(rs);
                    /* show short name only on the head slot of the span */
                    if (sl.span_start == k) {
                        const ItemDef* def = find_item(sl.item_id);
                        std::string nm = def ? def->name : "?";
                        if (invLine.size() < 44) {
                            invLine += nm + "[" + std::to_string(k) + "-" +
                                       std::to_string(k + sl.span_size - 1) + "] ";
                        }
                        if (nm.size() > 3) nm = nm.substr(0, 2);
                        draw_text(win, fBody, nm, sx + 4.f, sy + 4.f,
                                  10, C_GHOST, true);
                    } else {
                        draw_text_centered(win, fBody, "·",
                                           sx + IC_W/2.f, sy + IC_H/2.f - 3,
                                           10, C_GHOST);
                    }
                } else {
                    run++;
                    sf::RectangleShape rs({IC_W, IC_H});
                    rs.setPosition(sx, sy);
                    rs.setFillColor({16, 8, 12, 200});
                    rs.setOutlineThickness(1.f);
                    rs.setOutlineColor({60, 30, 40, 180});
                    win.draw(rs);
                }
            }
            if (run > largest_free) largest_free = run;

            /* used / free summary */
            char sum[80];
            snprintf(sum, 80, "Used: %d / 20    Largest free: %d",
                     used, largest_free);
            draw_text(win, fBody, sum, ix + 4.f, gy0 + 2*(IC_H+IC_GAP) + 4.f,
                      11, C_ASH);
            if (invLine.size() == 5) invLine += "empty";
            if (invLine.size() > 48) invLine = invLine.substr(0, 45) + "...";
            draw_text(win, fBody, invLine, ix + 4.f,
                      gy0 + 2*(IC_H+IC_GAP) + 16.f, 9, C_GHOST);

            /* STORAGE row */
            float st_y = gy0 + 2*(IC_H+IC_GAP) + 29.f;
            draw_text(win, fDisplay, "STORAGE",
                      ix, st_y, 11, C_GOLD, true, 1.4f);
            const float ST_W = 15.5f, ST_H = 15.f;
            std::string storageLine = "Store: ";
            for (int k = 0; k < STORAGE_SLOTS; k++) {
                int col = k % 20;
                float sx = ix + col * (ST_W);
                float sy = st_y + 15.f;
                const InvSlot& sl = snap.storage[viewPid][k];
                sf::RectangleShape rs({ST_W - 1.f, ST_H});
                rs.setPosition(sx, sy);
                if (sl.occupied) {
                    rs.setFillColor(item_color(sl.item_id));
                    if (sl.span_start == k && storageLine.size() < 44) {
                        const ItemDef* def = find_item(sl.item_id);
                        storageLine += std::string(def ? def->name : "?") + " ";
                    }
                } else {
                    rs.setFillColor({16, 8, 12, 200});
                }
                rs.setOutlineThickness(1.f);
                rs.setOutlineColor({60, 30, 40, 180});
                win.draw(rs);
            }
            if (storageLine.size() == 7) storageLine += "empty";
            if (storageLine.size() > 48) storageLine = storageLine.substr(0, 45) + "...";
            draw_text(win, fBody, storageLine, ix + 4.f, st_y + 31.f, 9, C_GHOST);

            float drop_y = st_y + 43.f;
            draw_text(win, fDisplay, "PANTRY / DROPS",
                      ix, drop_y, 10, C_GOLD, true, 1.3f);
            int shownDrops = 0;
            for (int d = 0; d < MAX_DROPS && shownDrops < 2; d++) {
                if (!snap.drops[d].active) continue;
                const ItemDef* def = find_item(snap.drops[d].item_id);
                std::string name = def ? def->name : "Weapon";
                if (name.size() > 15) name = name.substr(0, 14) + ".";
                char dropBuf[80];
                snprintf(dropBuf, 80, "%s  dmg %d  ttl %d",
                         name.c_str(), def ? def->dmg_bonus : 0,
                         snap.drops[d].ticks_remaining);
                draw_text(win, fBody, dropBuf,
                          ix + 4.f, drop_y + 16.f + shownDrops * 13.f,
                          9, C_GHOST);
                shownDrops++;
            }
            if (shownDrops == 0) {
                draw_text(win, fBody, "No active weapon drops",
                          ix + 4.f, drop_y + 16.f, 9, C_ASH);
            }
        }

        /*RIGHT: ARTIFACT WAIT/HOLD GRAPH */
        {
            float gx0 = GRAPH_X;
            float gy0 = STATS_Y + 8.f;
            draw_text(win, fDisplay, "RESOURCE GRAPH (LIVE STATE)",
                      gx0, gy0, 12, C_GOLD, true, 1.4f);

            /* 3 artifact nodes in a row */
            const char* lbls[3] = {"SOLAR", "LUNAR", "ECLIPSE"};
            const char* shorts[3]={"S","L","E"};
            sf::Color   cols[3] = {C_GOLD, C_BLUE, C_PURPLE};
            sf::Vector2f artPos[3];
            float ay = gy0 + 32.f;
            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                float ax = gx0 + 52.f + a * 104.f;
                artPos[a] = {ax, ay};
                bool active = snap.artifact_active[a];
                sf::Color fill   = active ? sf::Color{cols[a].r, cols[a].g, cols[a].b, 70}
                                          : sf::Color{40, 24, 30, 220};
                sf::Color border = active ? cols[a] : sf::Color{80, 60, 70, 180};
                draw_icon_circle(win, fDisplay, ax, ay, 18.f,
                                 shorts[a], fill, border,
                                 active ? cols[a] : C_ASH);
                draw_text_centered(win, fBody, lbls[a], ax, ay + 24.f,
                                   9, active ? cols[a] : C_ASH);
                /* holder text */
                std::string ht = "free";
                sf::Color   hc = C_ASH;
                if (snap.artifact_holder[a] >= 0) {
                    int k = snap.artifact_holder_kind[a];
                    int id = snap.artifact_holder[a];
                    if (k == ENT_PLAYER && id < snap.active_players) {
                        ht = std::string("held by ") + snap.players[id].name;
                        hc = C_GOLD;
                    } else if (k == ENT_ENEMY && id < snap.active_enemies) {
                        ht = std::string("held by ") + snap.enemies[id].name;
                        hc = C_CRIMSON;
                    }
                } else if (!active) {
                    ht = "inactive"; hc = {120, 70, 140, 220};
                }
                draw_text_centered(win, fBody, ht, ax, ay + 36.f, 9, hc);
            }

            /* small node row for entities  */
            float entY = ay + 70.f;
            std::vector<std::pair<sf::Vector2f, std::pair<int,int>>> entNodes;
            int n_p = snap.active_players;
            int n_e = snap.active_enemies;
            int total = n_p + n_e;
            float spacing = std::min(34.f, (GRAPH_W - 30.f) / std::max(total,1));

            for (int i = 0; i < n_p; i++) {
                float x = gx0 + 30.f + i * spacing;
                float y = entY;
                draw_icon_circle(win, fDisplay, x, y, 12.f,
                                 std::string("P") + std::to_string(i + 1),
                                 {40, 60, 120, 230}, C_GOLD, C_GHOST);
                draw_text_centered(win, fBody, snap.players[i].name,
                                   x, y + 18.f, 8,
                                   snap.players[i].alive ? C_GOLD : C_ASH);
                entNodes.push_back({{x,y}, {ENT_PLAYER, i}});
            }
            for (int i = 0; i < n_e; i++) {
                float x = gx0 + 30.f + (n_p + i) * spacing;
                float y = entY;
                draw_icon_circle(win, fDisplay, x, y, 12.f,
                                 std::string("E") + std::to_string(i + 1),
                                 {120, 30, 40, 230}, C_CRIMSON, C_GHOST);
                draw_text_centered(win, fBody, snap.enemies[i].name,
                                   x, y + 18.f, 8,
                                   snap.enemies[i].alive ? C_CRIMSON : C_ASH);
                entNodes.push_back({{x,y}, {ENT_ENEMY, i}});
            }

            const int NODE_COUNT = MAX_PLAYERS + MAX_ENEMIES;
            int nextNode[NODE_COUNT];
            bool inCycle[NODE_COUNT];
            for (int i = 0; i < NODE_COUNT; i++) {
                nextNode[i] = -1;
                inCycle[i] = false;
            }
            auto node_index = [](int kind, int id) {
                return (kind == ENT_PLAYER) ? id : (MAX_PLAYERS + id);
            };
            for (int i = 0; i < snap.active_players; i++) {
                int w = snap.player_wants[i];
                if (w < 0 || w >= ARTIFACT_COUNT) continue;
                if (snap.artifact_holder[w] < 0) continue;
                nextNode[i] = node_index(snap.artifact_holder_kind[w],
                                         snap.artifact_holder[w]);
            }
            for (int i = 0; i < snap.active_enemies; i++) {
                int w = snap.enemy_wants[i];
                if (w < 0 || w >= ARTIFACT_COUNT) continue;
                if (snap.artifact_holder[w] < 0) continue;
                nextNode[MAX_PLAYERS + i] =
                    node_index(snap.artifact_holder_kind[w],
                               snap.artifact_holder[w]);
            }
            int cycleStart = -1;
            for (int start = 0; start < NODE_COUNT && cycleStart < 0; start++) {
                if (nextNode[start] < 0) continue;
                int slow = start, fast = start;
                while (true) {
                    if (nextNode[slow] < 0) break;
                    slow = nextNode[slow];
                    if (nextNode[fast] < 0) break;
                    fast = nextNode[fast];
                    if (nextNode[fast] < 0) break;
                    fast = nextNode[fast];
                    if (slow == fast) { cycleStart = slow; break; }
                }
            }
            if (cycleStart >= 0) {
                int cur = cycleStart;
                for (int guard = 0; guard < NODE_COUNT; guard++) {
                    if (cur < 0 || cur >= NODE_COUNT) break;
                    inCycle[cur] = true;
                    cur = nextNode[cur];
                    if (cur == cycleStart) break;
                }
            }
            bool activeCycle = cycleStart >= 0;

            /* draw HOLDS edges (green solid) and WAITS edges (red dashed) */
            auto draw_arrow = [&](sf::Vector2f a, sf::Vector2f b,
                                  sf::Color col, bool dashed) {
                sf::Vector2f d = b - a;
                float len = std::sqrt(d.x*d.x + d.y*d.y);
                if (len < 1.f) return;
                d = {d.x / len, d.y / len};
                if (!dashed) {
                    sf::Vertex line[] = {
                        {a, col}, {b, col}
                    };
                    win.draw(line, 2, sf::Lines);
                } else {
                    /* dashed */
                    float seg = 4.f, gap = 3.f;
                    float t = 0.f;
                    while (t < len) {
                        float t2 = std::min(t + seg, len);
                        sf::Vector2f p1 = a + d * t;
                        sf::Vector2f p2 = a + d * t2;
                        sf::Vertex line[] = {{p1, col}, {p2, col}};
                        win.draw(line, 2, sf::Lines);
                        t = t2 + gap;
                    }
                }
                /* arrowhead */
                sf::Vector2f n = {-d.y, d.x};
                sf::Vector2f p1 = b - d * 6.f + n * 4.f;
                sf::Vector2f p2 = b - d * 6.f - n * 4.f;
                sf::ConvexShape head(3);
                head.setPoint(0, b);
                head.setPoint(1, p1);
                head.setPoint(2, p2);
                head.setFillColor(col);
                win.draw(head);
            };

            /* HOLDS: entity -> artifact (green) */
            for (int a = 0; a < ARTIFACT_COUNT; a++) {
                if (snap.artifact_holder[a] < 0) continue;
                int k = snap.artifact_holder_kind[a];
                int id = snap.artifact_holder[a];
                for (auto& en : entNodes) {
                    if (en.second.first == k && en.second.second == id) {
                        draw_arrow(en.first, artPos[a], {80, 200, 100, 220}, false);
                        break;
                    }
                }
            }

            /* WAITS: entity -> artifact (red dashed) */
            for (int i = 0; i < snap.active_players; i++) {
                int w = snap.player_wants[i];
                if (w < 0 || w >= ARTIFACT_COUNT) continue;
                int ni = node_index(ENT_PLAYER, i);
                int holderNode = (snap.artifact_holder[w] >= 0)
                    ? node_index(snap.artifact_holder_kind[w], snap.artifact_holder[w])
                    : -1;
                bool cycleEdge = activeCycle && inCycle[ni] &&
                    holderNode >= 0 && inCycle[holderNode];
                sf::Color waitColor = cycleEdge
                    ? sf::Color{255, 60, 80, 240}
                    : sf::Color{210, 160, 70, 190};
                for (auto& en : entNodes) {
                    if (en.second.first == ENT_PLAYER && en.second.second == i) {
                        draw_arrow(en.first, artPos[w], waitColor, true);
                        break;
                    }
                }
            }
            for (int i = 0; i < snap.active_enemies; i++) {
                int w = snap.enemy_wants[i];
                if (w < 0 || w >= ARTIFACT_COUNT) continue;
                int ni = node_index(ENT_ENEMY, i);
                int holderNode = (snap.artifact_holder[w] >= 0)
                    ? node_index(snap.artifact_holder_kind[w], snap.artifact_holder[w])
                    : -1;
                bool cycleEdge = activeCycle && inCycle[ni] &&
                    holderNode >= 0 && inCycle[holderNode];
                sf::Color waitColor = cycleEdge
                    ? sf::Color{255, 60, 80, 240}
                    : sf::Color{210, 160, 70, 190};
                for (auto& en : entNodes) {
                    if (en.second.first == ENT_ENEMY && en.second.second == i) {
                        draw_arrow(en.first, artPos[w], waitColor, true);
                        break;
                    }
                }
            }

            /* legend + deadlock counts */
            float legY = STATS_Y + STATS_H - 24.f;
            draw_text(win, fBody, "Green holds | Gold waits | Red cycle",
                      gx0, legY, 9, C_ASH);
            char dlbuf[64];
            snprintf(dlbuf, 64, "Detected: %d   resolved: %d   active cycle: %s",
                     snap.deadlocks_detected, snap.deadlocks_resolved,
                     activeCycle ? "YES" : "NO");
            draw_text(win, fBody, dlbuf, gx0, legY - 12.f, 9,
                      activeCycle ? sf::Color{255, 80, 100, 255} : C_ASH);
            if (activeCycle) {
                draw_text(win, fDisplay, "ACTIVE DEADLOCK",
                          gx0 + 190.f, gy0, 12,
                          sf::Color{255, 80, 110, 255}, true, 1.5f);
            } else if (deadlockTimer > 0.f) {
                draw_text(win, fDisplay, "DEADLOCK RESOLVED",
                          gx0 + 190.f, gy0, 12,
                          sf::Color{220, 180, 90, 255}, true, 1.5f);
            }
            if (deadlockTimer > 0.f && !deadlockEvent.empty()) {
                std::string detail = deadlockEvent;
                if (detail.size() > 48) detail = detail.substr(0, 45) + "...";
                draw_text(win, fBody, detail,
                          gx0, STATS_Y + STATS_H - 10.f, 8, C_GHOST);
            }
        }

        /*  RIGHT: OS CONCEPT MONITOR  */
        {
            float ox = OS_X;
            float oy = STATS_Y + 8.f;
            draw_text(win, fDisplay, "OS MONITOR",
                      ox, oy, 12, C_GOLD, true, 1.4f);

            std::string actor = "idle";
            if (snap.current_turn_kind == ENT_PLAYER &&
                snap.current_turn_id >= 0 &&
                snap.current_turn_id < snap.active_players) {
                actor = snap.players[snap.current_turn_id].name;
            } else if (snap.current_turn_kind == ENT_ENEMY &&
                       snap.current_turn_id >= 0 &&
                       snap.current_turn_id < snap.active_enemies) {
                actor = snap.enemies[snap.current_turn_id].name;
            }

            int nextKind = ENT_PLAYER;
            int nextId = -1;
            float bestReady = -1.f;
            int alivePlayers = 0, aliveEnemies = 0, stunnedEnemies = 0;
            for (int i = 0; i < snap.active_players; i++) {
                if (!snap.players[i].alive) continue;
                alivePlayers++;
                float r = (float)snap.players[i].stamina /
                          (float)std::max(snap.players[i].stamina_max, 1);
                if (r > bestReady) { bestReady = r; nextKind = ENT_PLAYER; nextId = i; }
            }
            for (int i = 0; i < snap.active_enemies; i++) {
                if (!snap.enemies[i].alive) continue;
                aliveEnemies++;
                if (snap.enemies[i].stunned_ticks > 0) stunnedEnemies++;
                float r = (float)snap.enemies[i].stamina /
                          (float)std::max(snap.enemies[i].stamina_max, 1);
                if (r > bestReady) { bestReady = r; nextKind = ENT_ENEMY; nextId = i; }
            }

            std::string nextName = "--";
            if (nextKind == ENT_PLAYER && nextId >= 0)
                nextName = snap.players[nextId].name;
            if (nextKind == ENT_ENEMY && nextId >= 0)
                nextName = snap.enemies[nextId].name;

            draw_text(win, fBody, "Scheduler: stamina priority",
                      ox, oy + 22.f, 10, {120,180,220,255}, true);
            draw_text(win, fBody, "Current: " + actor,
                      ox, oy + 36.f, 10, C_GHOST);
            draw_text(win, fBody, "Next ready: " + nextName,
                      ox, oy + 50.f, 10, C_ASH);
            draw_bar(win, ox, oy + 66.f, OS_W - 16.f, 6.f,
                     std::max(0.f, std::min(bestReady, 1.f)), C_BLUE);

            char procBuf[96];
            snprintf(procBuf, 96, "Initial:%d  Spawned:%d/10  Killed:%d/10",
                     snap.initial_enemies_spawned,
                     snap.total_enemies_spawned,
                     snap.enemies_killed);
            draw_text(win, fBody, "Enemy lifecycle",
                      ox, oy + 82.f, 10, C_GOLD, true);
            draw_text(win, fBody, procBuf,
                      ox, oy + 96.f, 9, C_GHOST);
            snprintf(procBuf, 96, "Respawns left: %d",
                     std::max(0, 10 - snap.total_enemies_spawned));
            draw_text(win, fBody, procBuf,
                      ox, oy + 109.f, 9, C_ASH);

            if (snap.human_process_count > 1) {
                snprintf(procBuf, 96, "PIDs A:%d H1:%d H2:%d ASP:%d",
                         (int)snap.arbiter_pid,
                         (int)snap.hip_pids[0],
                         (int)snap.hip_pids[1],
                         (int)snap.asp_pid);
            } else {
                snprintf(procBuf, 96, "PIDs A:%d  HIP:%d  ASP:%d",
                         (int)snap.arbiter_pid, (int)snap.hip_pid, (int)snap.asp_pid);
            }
            draw_text(win, fBody, "Processes / threads",
                      ox, oy + 124.f, 10, C_GOLD, true);
            draw_text(win, fBody, procBuf,
                      ox, oy + 137.f, 9, C_GHOST);
            char thBuf[96];
            if (snap.human_process_count > 1) {
                snprintf(thBuf, 96, "This HIP: %d/%d alive | ASP enemies: %d",
                         count_owned_alive_players(snap),
                         count_owned_players(snap.active_players),
                         aliveEnemies);
            } else {
                snprintf(thBuf, 96, "HIP player threads: %d/%d | ASP enemies: %d",
                         alivePlayers, snap.active_players, aliveEnemies);
            }
            draw_text(win, fBody, thBuf,
                      ox, oy + 149.f, 9, C_ASH);

            std::string stunLine = "SIGUSR stun: none";
            if (snap.stun_target_enemy >= 0 &&
                snap.stun_target_enemy < snap.active_enemies) {
                stunLine = std::string("SIGUSR stun: ") +
                           snap.enemies[snap.stun_target_enemy].name;
            } else if (stunnedEnemies > 0) {
                stunLine = "SIGUSR stun: active";
            }
            draw_text(win, fBody, stunLine,
                      ox, oy + 161.f, 9, stunnedEnemies ? C_PURPLE : C_ASH);

            std::string aspLine = "ASP: running";
            sf::Color aspCol = C_GREEN;
            if (snap.ultimate_pending || stunnedEnemies > 3) {
                aspLine = "ASP: paused by ultimate signal";
                aspCol = C_PURPLE;
            } else if (snap.npc_turn_active) {
                aspLine = "ASP: enemy turn in flight";
                aspCol = C_CRIMSON;
            }
            draw_text(win, fBody, aspLine,
                      ox, oy + 172.f, 9, aspCol);
        }

        /*
           5. ACTION BAR (BOTTOM)
        */
        draw_panel(win, 0, ACTION_Y, WIN_W, ACTION_H, C_BLOOD, {10, 5, 8, 245});

        if (btnsBuilt && turn_snapshot.active) {
            int pid2 = turn_snapshot.player_id;
            std::string ph = std::string(snap.players[pid2].name) +
                             "  -  " + action_label(targetMode) + " TARGET MODE";
            float pulse = 0.5f + 0.5f * std::sin(totalTime * 3.f);
            draw_text_centered(win, fDisplay, ph, WIN_W/2.f, ACTION_Y + 14.f,
                               14, lerp(C_GOLD, C_EMBER, pulse), true, 1.6f);

            /* draw all action band buttons */
            auto drawSelected = [&](const UiBtn& b) {
                sf::Vector2f pos = b.shape.getPosition();
                sf::Vector2f sz = b.shape.getSize();
                sf::RectangleShape sel({sz.x + 5.f, sz.y + 5.f});
                sel.setPosition(pos.x - 2.5f, pos.y - 2.5f);
                sel.setFillColor(C_TRANS);
                sel.setOutlineThickness(2.f);
                sel.setOutlineColor({240, 220, 150, 240});
                win.draw(sel);
            };
            if (targetMode == ACT_STRIKE) drawSelected(strikeBtn);
            else if (targetMode == ACT_EXHAUST) drawSelected(exhaustBtn);
            else if (targetMode == ACT_STUN_SIGNAL) drawSelected(stunBtn);
            else drawSelected(weaponBtn);

            win.draw(strikeBtn.shape);  win.draw(strikeBtn.label);
            win.draw(exhaustBtn.shape); win.draw(exhaustBtn.label);
            win.draw(weaponBtn.shape);  win.draw(weaponBtn.label);
            win.draw(stunBtn.shape);    win.draw(stunBtn.label);
            for (auto& b : enemyBtns)   { win.draw(b.shape); win.draw(b.label); }
            for (auto& b : playerTargetBtns) { win.draw(b.shape); win.draw(b.label); }
            for (auto& b : dropBtns)    { win.draw(b.shape); win.draw(b.label); }
            for (auto& b : storageBtns) { win.draw(b.shape); win.draw(b.label); }
            for (auto& b : acquireBtns) { win.draw(b.shape); win.draw(b.label); }
            for (auto& b : releaseBtns) { win.draw(b.shape); win.draw(b.label); }
            win.draw(healBtn.shape);  win.draw(healBtn.label);
            win.draw(skipBtn.shape);  win.draw(skipBtn.label);
            win.draw(quitBtn.shape);  win.draw(quitBtn.label);
            if (ultimateBtnBuilt) {
                win.draw(ultimateBtn.shape); win.draw(ultimateBtn.label);
            }
            bool ultInvReady =
                snap.players[pid2].holds_artifact[ART_SOLAR] &&
                snap.players[pid2].holds_artifact[ART_LUNAR] &&
                snapshot_has_item(pid2, 1) &&
                snapshot_has_item(pid2, 2);
            if (!ultInvReady) {
                draw_text_centered(win, fBody,
                    "Ultimate disabled: needs Solar Core + Lunar Blade in active inventory",
                    WIN_W/2.f, ACTION_Y + 102.f, 9, C_ASH);
            }
        } else {
            draw_text_centered(win, fDisplay, "AWAITING TURN…",
                               WIN_W/2.f, ACTION_Y + ACTION_H/2.f,
                               16, C_ASH, true, 1.6f);
        }

        /*
           6. SCREEN-LEVEL OVERLAYS (events / ultimate flash / deadlock)*/

        if (deadlockTimer > 0.f && !deadlockEvent.empty()) {
            float a = std::min(1.f, deadlockTimer / 0.5f);
            sf::RectangleShape bg({560.f, 32.f});
            bg.setOrigin(280.f, 16.f);
            bg.setPosition(WIN_W/2.f, TOP_H + 18.f);
            bg.setFillColor({70, 14, 16, (sf::Uint8)(220 * a)});
            bg.setOutlineThickness(2.f);
            bg.setOutlineColor({220, 100, 220, (sf::Uint8)(220 * a)});
            win.draw(bg);
            std::string shownDeadlock = deadlockEvent;
            if (shownDeadlock.size() > 82)
                shownDeadlock = shownDeadlock.substr(0, 79) + "...";
            draw_text_centered(win, fDisplay, shownDeadlock,
                               WIN_W/2.f, TOP_H + 18.f, 13,
                               {255, 220, 230, (sf::Uint8)(255 * a)},
                               true, 1.4f);
        }

        if (ult_flash_snapshot > 0.f) {
            sf::RectangleShape flash({(float)WIN_W, (float)WIN_H});
            flash.setFillColor({255, 240, 200,
                                (sf::Uint8)(180 * ult_flash_snapshot)});
            win.draw(flash);
        }
        if (ult_text_snapshot > 0.f) {
            float a = std::min(1.f, ult_text_snapshot / 0.5f);
            draw_text_centered(win, fDisplay, "ULTIMATE!",
                               WIN_W/2.f, WIN_H/2.f, 80,
                               {220, 180, 60, (sf::Uint8)(255 * a)},
                               true, 4.f);
        }

        win.display();
    }

    if (shm->game_state == GAME_WON)
        ui_log_shared("[UI] exiting: GAME_WON");
    else if (shm->game_state == GAME_LOST)
        ui_log_shared("[UI] exiting: GAME_LOST");
    else if (shm->game_state == GAME_QUIT)
        ui_log_shared("[UI] exiting: GAME_QUIT");

    /*
       END SCREEN
    */
    if (win.isOpen()) {
        std::string endMsg;
        sf::Color   endCol;
        if (shm->game_state == GAME_WON) {
            endMsg = "VICTORY  —  ALL ENEMIES SLAIN";
            endCol = C_GOLD;
        } else if (shm->game_state == GAME_LOST) {
            endMsg = "DEFEATED  —  YOUR PARTY FALLS";
            endCol = C_CRIMSON;
        } else {
            endMsg = "— Chrono Rift Ends —";
            endCol = C_ASH;
        }
        int kills = snap.enemies_killed;
        int gs = (int)gameClock.getElapsedTime().asSeconds();
        char tbuf[32]; snprintf(tbuf, 32, "Time: %02d:%02d", gs/60, gs%60);
        char kbuf[32]; snprintf(kbuf, 32, "Kills: %d / 10", kills);
        char dbuf[64]; snprintf(dbuf, 64, "Deadlocks resolved: %d / detected: %d",
                                snap.deadlocks_resolved, snap.deadlocks_detected);
        sf::Clock endClock;
        while (win.isOpen() && endClock.getElapsedTime().asSeconds() < 8.f) {
            sf::Event ev2;
            while (win.pollEvent(ev2)) {
                if (ev2.type == sf::Event::Closed) win.close();
                if (ev2.type == sf::Event::KeyPressed) win.close();
            }
            win.clear(C_VOID);
            sf::VertexArray g(sf::Quads, 4);
            g[0] = {{0,0}, C_VOID};
            g[1] = {{(float)WIN_W,0}, {16,6,10,255}};
            g[2] = {{(float)WIN_W,(float)WIN_H}, {12,4,8,255}};
            g[3] = {{0,(float)WIN_H}, C_VOID};
            win.draw(g);
            draw_text_centered(win, fDisplay, endMsg,
                               WIN_W/2.f, WIN_H/2.f - 60.f, 36, endCol, true, 2.f);
            draw_text_centered(win, fBody, kbuf,
                               WIN_W/2.f, WIN_H/2.f + 0.f, 16, C_GHOST);
            draw_text_centered(win, fBody, tbuf,
                               WIN_W/2.f, WIN_H/2.f + 24.f, 16, C_GHOST);
            draw_text_centered(win, fBody, dbuf,
                               WIN_W/2.f, WIN_H/2.f + 48.f, 14, C_ASH);
            draw_text_centered(win, fBody, "Press any key to exit",
                               WIN_W/2.f, WIN_H/2.f + 90.f, 14, C_ASH);
            win.display();
        }
    }

    /* ── cleanup ── */
    pthread_mutex_lock(&g_input_mutex);
    g_do_quit = 1;
    pthread_mutex_unlock(&g_input_mutex);
    g_render_thread_running = 0;
    pthread_join(renderThread, nullptr);
    for (int i = 0; i < shm->active_players; i++) {
        sem_post(&shm->player_turn_sem[i]);
        if (threadStarted[i]) pthread_join(threads[i], nullptr);
    }
    munmap(shm, sizeof(SharedState));
    return 0;
}


