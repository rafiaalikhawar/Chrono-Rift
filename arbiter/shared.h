#ifndef SHARED_H
#define SHARED_H
// Data shared by Arbiter, HIP, and ASP through POSIX shared memory.
#include <pthread.h>
#include <semaphore.h>
#include <sys/types.h>




#define SHM_NAME "/chrono_rift_shm"




#define STAMINA_MAX_PLAYER 100
#define STAMINA_MAX_ENEMY  150
#define MAX_DROPS 16
#define DROP_PROBABILITY 100  // demo-stable: every eligible defeated enemy exposes drop mechanics




#define MAX_PLAYERS 4
#define MAX_HUMAN_PROCS 2
#define MAX_ENEMIES 9
#define INVENTORY_SLOTS 20
#define STORAGE_SLOTS 20
#define LOG_SLOTS 64
#define LOG_MSG_LEN 96
#define NAME_LEN 32
#define ARTIFACT_COUNT 3




enum { GAME_INIT, GAME_RUNNING, GAME_WON, GAME_LOST, GAME_QUIT };
enum { ENT_PLAYER, ENT_ENEMY };
enum { ART_SOLAR, ART_LUNAR, ART_ECLIPSE };




typedef enum {
  REQ_EMPTY = 0,
  REQ_PENDING,
  REQ_DONE
} RequestStatus;




typedef enum {
  ACT_NONE = 0,
  ACT_STRIKE,
  ACT_EXHAUST,
  ACT_USE_WEAPON,
  ACT_SWAP_IN,
  ACT_HEAL,
  ACT_SKIP,
  ACT_ULTIMATE,
  ACT_PICKUP,
  ACT_ACQUIRE_ARTIFACT,
  ACT_RELEASE_ARTIFACT,
  ACT_STUN_SIGNAL,   // Arbiter sends SIGUSR1 after writing stun state
  ACT_QUIT           // HIP asks arbiter to quit through SIGTERM
} ActionKind;




typedef struct {
  RequestStatus status;
  ActionKind   action;
  int submitter_kind;
  int submitter_id;
  int target_kind;
  int target_id;
  int weapon_slot;
  int storage_slot;
  int drop_slot;
  int artifact_id;
} ActionRequest;




struct Entity {
  int  id;
  int  kind;
  char name[NAME_LEN];
  int  damage;
  int  hp;
  int  hp_max;
  int  speed;
  int  attack;
  int  stamina;
  double stamina_fraction;
  int  stamina_max;
  int  alive;
  int  stunned_ticks;           // display countdown; logic uses stunned_until_ms
  long long stunned_until_ms;   // wall-clock expiry time in ms; -1 means not stunned
  int  last_acted_tick;
  int  holds_artifact[ARTIFACT_COUNT];
  int  weapon_item_id;
  int  ultimate_cooldown;
  int  artifact_wait_ticks;
};




struct InvSlot {
  int occupied;
  int item_id;
  int owner_id;
  int span_start;
  int span_size;
};




struct CombatLog {
  char msgs[LOG_SLOTS][LOG_MSG_LEN];
  int  head;
  int  count;
  unsigned long total_written;
};




struct WeaponDrop {
  int active;
  int item_id;
  int killed_by_id;
  int killed_by_kind;
  int ticks_remaining;
};




struct SharedState {
  int game_state;
  int enemies_killed;
  int initial_enemies_spawned;
  int total_enemies_spawned;
  int active_enemies;
  int active_players;




  Entity players[MAX_PLAYERS];
  Entity enemies[MAX_ENEMIES];




  int   current_turn_kind;
  int   current_turn_id;
  sem_t player_turn_sem[MAX_PLAYERS];
  sem_t enemy_turn_sem[MAX_ENEMIES];
  pid_t player_thread_tids[MAX_PLAYERS];
  pid_t enemy_thread_tids[MAX_ENEMIES];




  InvSlot         inventory[MAX_PLAYERS][INVENTORY_SLOTS];
  InvSlot         storage[MAX_PLAYERS][STORAGE_SLOTS];
  pthread_mutex_t inv_mutex;




  int artifact_holder[ARTIFACT_COUNT];
  int artifact_holder_kind[ARTIFACT_COUNT];
  int artifact_active[ARTIFACT_COUNT];
  int artifact_ever_held[ARTIFACT_COUNT];
  pthread_mutex_t artifact_mutex;




  int player_wants[MAX_PLAYERS];
  int enemy_wants[MAX_ENEMIES];




  int deadlocks_detected;
  int deadlocks_resolved;




  CombatLog       log;
  pthread_mutex_t log_mutex;
  pthread_mutex_t state_mutex;




  // Process IDs are written by the arbiter after fork/exec.
  pid_t arbiter_pid;
  pid_t asp_pid;
  pid_t hip_pid;
  int multiplayer_enabled;
  int human_process_count;
  pid_t hip_pids[MAX_HUMAN_PROCS];
  int pvp_enabled;
  int pvp_winner_hip;
  // Signal coordination fields used for stun, Ultimate, and NPC timeout.
  int stun_target_enemy;  // enemy index being signalled; -1 = none
  int stun_target_player; // player index being signalled; -1 = none
  int ultimate_pending;
  int ultimate_player_id;
  int npc_turn_active;    // 1 while an enemy turn is being timed




  ActionRequest   pending_action;
  pthread_mutex_t action_mutex;
  sem_t           action_ready_sem;
  sem_t           action_done_sem;




  WeaponDrop      drops[MAX_DROPS];
  pthread_mutex_t drops_mutex;
};




#endif











