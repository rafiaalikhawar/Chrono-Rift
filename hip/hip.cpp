#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <signal.h>
#include <time.h>


#include "../arbiter/shared.h"
#include "../arbiter/shared_helpers.h"
#include "../arbiter/inventory.h"
#include "../arbiter/artifact.h"


static SharedState* shm = NULL;


/* ═══════════════════════════════════════════════════════════════
  stdin mutex — only one player thread may call scanf at a time.
  Without this, two threads racing on the same fd produce garbage.
  ═══════════════════════════════════════════════════════════════ */
static pthread_mutex_t stdin_mutex = PTHREAD_MUTEX_INITIALIZER;


static SharedState* attach_shm() {
   int fd = shm_open(SHM_NAME, O_RDWR, 0666);
   if (fd < 0) { perror("[HIP] shm_open"); return NULL; }
   SharedState* s = (SharedState*) mmap(NULL, sizeof(SharedState),
                                        PROT_READ | PROT_WRITE,
                                        MAP_SHARED, fd, 0);
   if (s == MAP_FAILED) {
       perror("[HIP] mmap");
       close(fd);
       return NULL;
   }
   close(fd);
   return s;
}


/* ═══════════════════════════════════════════════════════════════
  Phase B helper — stun via direct signal


  The player does NOT send SIGUSR1 itself — it submits ACT_STUN_SIGNAL
  to the arbiter via the normal action channel.  The arbiter writes the
  target enemy index into shm->stun_target_enemy and then sends
  SIGUSR1 to ASP.  This preserves the "arbiter is sole state modifier"
  invariant while still delivering an async signal to ASP.


  Spec §5 quote satisfied:
    "The attacking process must deliver a message that forces the target
     process to pause its current logic without the target process
     actively checking a flag or a pipe."
  ═══════════════════════════════════════════════════════════════ */
static void do_stun_action(int pid, int enemy_target_idx) {
   ActionRequest req = {};
   req.submitter_kind = ENT_PLAYER;
   req.submitter_id   = pid;
   req.action         = ACT_STUN_SIGNAL;
   req.target_kind    = ENT_ENEMY;
   req.target_id      = enemy_target_idx;
   submit_action(shm, &req);
   printf("[HIP] Player%d submitted STUN on Enemy%d\n", pid + 1, enemy_target_idx + 1);
}


/* ═══════════════════════════════════════════════════════════════
  Phase B helper — quit via SIGTERM


  Spec §10 quit condition:
    "The Player chooses to quit — Arbiter is sent SIGTERM by HIP"


  The player submits ACT_QUIT.  apply_action() in arbiter calls
  kill(arbiter_pid, SIGTERM), triggering on_sigterm() → clean shutdown.
  ═══════════════════════════════════════════════════════════════ */
static void do_quit_action(int pid) {
   ActionRequest req = {};
   req.submitter_kind = ENT_PLAYER;
   req.submitter_id   = pid;
   req.action         = ACT_QUIT;
   submit_action(shm, &req);
}


/* ═══════════════════════════════════════════════════════════════
  print_enemy_menu — show alive enemies and return a mapping from
  menu number (1-based) to internal enemy index.


  alive_map[] is filled by this function; caller passes a
  MAX_ENEMIES-sized array.  Returns the count of alive enemies.


  Must be called with stdin_mutex held (or before threads start),
  since it writes to stdout which is shared.
  ═══════════════════════════════════════════════════════════════ */
static int print_enemy_menu(int alive_map[MAX_ENEMIES]) {
   int count = 0;
   printf("\n  ┌─ Enemies ──────────────────────────┐\n");
   for (int i = 0; i < shm->active_enemies; i++) {
       Entity* e = &shm->enemies[i];
       if (!e->alive) continue;
       alive_map[count] = i;   /* menu option (count+1) maps to index i */
       printf("  │  [%d] %-16s  HP: %d/%d",
              count + 1, e->name, e->hp, e->hp_max);
       if (e->stunned_ticks > 0)
           printf("  (stunned %d)", e->stunned_ticks);
       printf("\n");
       count++;
   }
   printf("  │  [0] Quit\n");
   printf("  └────────────────────────────────────┘\n");
   return count;
}


/* ═══════════════════════════════════════════════════════════════
  read_enemy_choice — prompt the human and return the chosen
  internal enemy index, or -1 for quit / no enemies.


  Holds stdin_mutex for the duration so concurrent player threads
  don't interleave their prompts and reads.
  ═══════════════════════════════════════════════════════════════ */
static int read_enemy_choice(int pid) {
   pthread_mutex_lock(&stdin_mutex);


   int alive_map[MAX_ENEMIES];
   int n = print_enemy_menu(alive_map);


   int chosen_idx = -1;


   if (n == 0) {
       printf("  (no enemies alive)\n");
       pthread_mutex_unlock(&stdin_mutex);
       return -1;
   }


   while (1) {
       printf("  Player%d — pick target (1-%d, or 0 to quit): ", pid + 1, n);
       fflush(stdout);


       int choice = -1;
       if (scanf("%d", &choice) != 1) {
           /* clear bad input */
           int c;
           while ((c = getchar()) != '\n' && c != EOF) {}
           printf("  Invalid input. Try again.\n");
           continue;
       }


       if (choice == 0) {
           /* player wants to quit */
           chosen_idx = -2;   /* sentinel: -2 means quit */
           break;
       }
       if (choice >= 1 && choice <= n) {
           chosen_idx = alive_map[choice - 1];
           break;
       }
       printf("  Choice out of range. Try again.\n");
   }


   pthread_mutex_unlock(&stdin_mutex);
   return chosen_idx;
}


/* ═══════════════════════════════════════════════════════════════
  PLAYER THREAD — now interactive.


  Auto-pilot decisions (heal, pickup, artifact, ultimate) are kept
  fully automatic — they don't require target choice from the human.
  Only the "which enemy do I attack / stun" decision is interactive.


  The stun-every-10-turns rule is preserved but now prompts the
  human to confirm / choose the stun target.
  ═══════════════════════════════════════════════════════════════ */
static void* player_thread(void* arg) {
   int pid = *((int*) arg);
   free(arg);
   int turn_count = 0;
   pthread_mutex_lock(&shm->state_mutex);
   shm->player_thread_tids[pid] = (pid_t)syscall(SYS_gettid);
   pthread_mutex_unlock(&shm->state_mutex);


   while (shm->game_state == GAME_RUNNING) {
       if (sem_wait_retry_until_running(&shm->player_turn_sem[pid], shm) < 0)
           break;


       if (shm->game_state != GAME_RUNNING) break;
       if (!shm->players[pid].alive) continue;


       Entity* me = &shm->players[pid];
       printf("\n[HIP] === %s's turn (HP %d/%d  stamina %d) ===\n",
              me->name, me->hp, me->hp_max, me->stamina);


       /* ── auto: check for weapon drop pickup first ── */
       int picked_up = 0;
       for (int d = 0; d < MAX_DROPS; d++) {
           if (shm->drops[d].active) {
               ActionRequest req = {};
               req.action         = ACT_PICKUP;
               req.submitter_kind = ENT_PLAYER;
               req.submitter_id   = pid;
               req.drop_slot      = d;
               submit_action(shm, &req);
               printf("[HIP] %s auto-picked up a weapon drop.\n", me->name);
               picked_up = 1;
               break;
           }
       }
       if (picked_up) { turn_count++; continue; }


       /* ── auto: heal when below 30 % HP ── */
       int my_hp     = me->hp;
       int my_hp_max = me->hp_max;
       if (my_hp * 100 < my_hp_max * 30) {
           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           req.action         = ACT_HEAL;
           submit_action(shm, &req);
           printf("[HIP] %s auto-healed (HP was low).\n", me->name);
           turn_count++;
           continue;
       }


       /* ── check whether any enemies are alive at all ── */
       pthread_mutex_lock(&shm->state_mutex);
       int any_alive = 0;
       for (int i = 0; i < shm->active_enemies; i++)
           if (shm->enemies[i].alive) { any_alive = 1; break; }
       pthread_mutex_unlock(&shm->state_mutex);


       if (!any_alive) {
           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           req.action         = ACT_SKIP;
           submit_action(shm, &req);
           turn_count++;
           continue;
       }


       /* ── auto: artifact / ultimate logic (unchanged from Phase A) ── */
       int on_cooldown = shm->players[pid].ultimate_cooldown > 0;


       int want_artifact = -1;
       if (!on_cooldown) {
           int pref[ARTIFACT_COUNT] = { ART_SOLAR, ART_LUNAR, ART_ECLIPSE };
           int already_holds_one =
               shm->players[pid].holds_artifact[ART_SOLAR] ||
               shm->players[pid].holds_artifact[ART_LUNAR];


           pthread_mutex_lock(&shm->artifact_mutex);
           for (int i = 0; i < ARTIFACT_COUNT; i++) {
               int a = pref[i];
               if (!shm->artifact_active[a]) continue;
               if (shm->players[pid].holds_artifact[a]) continue;
               if (shm->artifact_holder[a] == -1) { want_artifact = a; break; }
               if (already_holds_one)              { want_artifact = a; break; }
           }
           pthread_mutex_unlock(&shm->artifact_mutex);
       }


       int has_solar = shm->players[pid].holds_artifact[ART_SOLAR];
       int has_lunar = shm->players[pid].holds_artifact[ART_LUNAR];


       /* Declared here so no goto crosses their initialization. */
       int stun_this_turn = (turn_count > 0 && (turn_count % 10) == 0);
       int target_idx = -1;


       if (has_solar && has_lunar && !on_cooldown) {
           /* ── auto: Ultimate — human picks the target ── */
           int ult_target = read_enemy_choice(pid);
           if (ult_target == -2) { do_quit_action(pid); break; }
           if (ult_target < 0) {
               /* no enemies left — fall through to skip */
               ActionRequest req = {};
               req.submitter_kind = ENT_PLAYER;
               req.submitter_id   = pid;
               req.action         = ACT_SKIP;
               submit_action(shm, &req);
               turn_count++;
               continue;
           }


           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           req.action         = ACT_ULTIMATE;
           req.target_kind    = ENT_ENEMY;
           req.target_id      = ult_target;
           submit_action(shm, &req);
           printf("[HIP] %s unleashes ULTIMATE on %s!\n",
                  me->name, shm->enemies[ult_target].name);
           turn_count++;
           continue;
       }


       if (want_artifact >= 0) {
           /* ── auto: grab an artifact ── */
           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           req.action         = ACT_ACQUIRE_ARTIFACT;
           req.artifact_id    = want_artifact;
           submit_action(shm, &req);
           turn_count++;
           continue;
       }


       /* ════════════════════════════════════════════════════════════
          INTERACTIVE section — human picks which enemy to target.


          Every 10 turns we offer a stun instead of a normal attack.
          The human can still override by picking any enemy normally
          (the stun prompt is just an info line, not a forced choice).
          ════════════════════════════════════════════════════════════ */
       if (stun_this_turn) {
           printf("[HIP] Turn %d — stun opportunity! Pick an enemy to stun:\n",
                  turn_count);
       }


       target_idx = read_enemy_choice(pid);


       if (target_idx == -2) {
           /* human typed 0 — quit */
           do_quit_action(pid);
           break;
       }
       if (target_idx < 0) {
           /* no enemies left (race: they all just died) */
           goto skip_turn;
       }


       if (stun_this_turn) {
           do_stun_action(pid, target_idx);
           turn_count++;
           continue;
       }


       /* normal attack — use best weapon if available, else bare-hand strike */
       {
           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           int best = inv_best_weapon_slot(shm, pid);
           if (best >= 0) {
               req.action      = ACT_USE_WEAPON;
               req.target_kind = ENT_ENEMY;
               req.target_id   = target_idx;
               req.weapon_slot = best;
           } else {
               req.action      = ACT_STRIKE;
               req.target_kind = ENT_ENEMY;
               req.target_id   = target_idx;
           }
           submit_action(shm, &req);
           printf("[HIP] %s attacks %s.\n",
                  me->name, shm->enemies[target_idx].name);
       }


       turn_count++;
       continue;


   skip_turn:
       {
           ActionRequest req = {};
           req.submitter_kind = ENT_PLAYER;
           req.submitter_id   = pid;
           req.action         = ACT_SKIP;
           submit_action(shm, &req);
       }
       turn_count++;
   }
   return NULL;
}


/* ═══════════════════════════════════════════════════════════════
  SIGTERM handler — arbiter sent us SIGTERM on shutdown
  ═══════════════════════════════════════════════════════════════ */
static void hip_sigterm(int sig) {
   (void) sig;
   if (shm) shm->game_state = GAME_QUIT;
}


static void hip_sigusr1(int sig) {
   (void) sig;
   write(STDOUT_FILENO,
         "[HIP][SIGNAL] stun interrupt received\n",
         sizeof("[HIP][SIGNAL] stun interrupt received\n") - 1);
}


/* ═══════════════════════════════════════════════════════════════
  MAIN
  ═══════════════════════════════════════════════════════════════ */
int main() {
   printf("[HIP] started, pid=%d\n", getpid());


   shm = attach_shm();
   if (!shm) return 1;


   /* ── Phase B: install SIGTERM handler ── */
   struct sigaction sa;
   memset(&sa, 0, sizeof(sa));
   sigemptyset(&sa.sa_mask);
   sa.sa_handler = hip_sigterm;
   sa.sa_flags   = 0;
   sigaction(SIGTERM, &sa, NULL);
   sa.sa_handler = hip_sigusr1;
   sa.sa_flags   = 0;
   sigaction(SIGUSR1, &sa, NULL);


   printf("[HIP] attached, spawning %d player threads\n", shm->active_players);


   pthread_t threads[MAX_PLAYERS];
   for (int i = 0; i < shm->active_players; i++) {
       int* arg = (int*) malloc(sizeof(int));
       *arg = i;
       pthread_create(&threads[i], NULL, player_thread, arg);
   }
   for (int i = 0; i < shm->active_players; i++)
       pthread_join(threads[i], NULL);


   printf("[HIP] all player threads exited\n");
   munmap(shm, sizeof(SharedState));
   return 0;
}




