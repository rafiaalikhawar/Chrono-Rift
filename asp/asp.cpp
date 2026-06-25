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
#include "../arbiter/artifact.h"




static SharedState* shm = NULL;


static int enemy_resource_probe(int eid, int turn_count) {
  unsigned int art_rng = ROLL_SEED + eid * 29 + turn_count * 53;
  int art_roll = rand_range(&art_rng, 1, 100);
  if (art_roll > 40) return -1;


  int pref[ARTIFACT_COUNT] = { ART_LUNAR, ART_SOLAR, ART_ECLIPSE };
  int already_holds_one =
      shm->enemies[eid].holds_artifact[ART_SOLAR] ||
      shm->enemies[eid].holds_artifact[ART_LUNAR];


  int requested_artifact = -1;


  pthread_mutex_lock(&shm->artifact_mutex);
  for (int i = 0; i < ARTIFACT_COUNT; i++) {
     int a = pref[i];
     if (!shm->artifact_active[a]) continue;
     if (shm->enemies[eid].holds_artifact[a]) continue;


     if (shm->artifact_holder[a] == -1 &&
         artifact_has_capacity(shm, ENT_ENEMY, eid, a)) {
        requested_artifact = a;
        break;
     }


     if (already_holds_one &&
         shm->artifact_holder_kind[a] == ENT_PLAYER &&
         artifact_has_capacity(shm, ENT_ENEMY, eid, a)) {
        requested_artifact = a;
        break;
     }
  }
  pthread_mutex_unlock(&shm->artifact_mutex);
  return requested_artifact;
}


static SharedState* attach_shm() {
  int fd = shm_open(SHM_NAME, O_RDWR, 0666);
  if (fd < 0) { perror("[ASP] shm_open"); return NULL; }
  SharedState* s = (SharedState*) mmap(NULL, sizeof(SharedState),
                                       PROT_READ | PROT_WRITE,
                                       MAP_SHARED, fd, 0);
  if (s == MAP_FAILED) {
     perror("[ASP] mmap");
     close(fd);
     return NULL;
  }
  close(fd);
  return s;
}




/* SIGUSR1 is the async stun notification.
   The arbiter already wrote the stun time into shared memory before this. */
static void asp_sigusr1(int sig) {
  (void) sig;
  write(STDOUT_FILENO,
        "[ASP][SIGNAL] stun interrupt received\n",
        sizeof("[ASP][SIGNAL] stun interrupt received\n") - 1);
}




/* Arbiter sends SIGTERM during shutdown; enemy threads notice GAME_QUIT. */
static void asp_sigterm(int sig) {
  (void) sig;
  if (shm) shm->game_state = GAME_QUIT;
}





// One ASP thread controls one enemy.
static void* enemy_thread(void* arg) {
  int eid = *((int*) arg);
  free(arg);
  int turn_count = 0;
  pthread_mutex_lock(&shm->state_mutex);
  shm->enemy_thread_tids[eid] = (pid_t)syscall(SYS_gettid);
  pthread_mutex_unlock(&shm->state_mutex);




  while (shm->game_state == GAME_RUNNING) {
      if (sem_wait_retry_until_running(&shm->enemy_turn_sem[eid], shm) < 0)
          break;




      if (shm->game_state != GAME_RUNNING) break;
      if (!shm->enemies[eid].alive) continue;




      Entity* me = &shm->enemies[eid];
      printf("[ASP] %s taking turn (hp=%d stamina=%d)\n",
             me->name, me->hp, me->stamina);




      pthread_mutex_lock(&shm->state_mutex);




      int alive_ids[MAX_PLAYERS];
      int alive_n = 0;
      for (int i = 0; i < shm->active_players; i++)
          if (shm->players[i].alive) alive_ids[alive_n++] = i;




      int target_idx = -1;
      if (alive_n > 0) {
          unsigned int rng = ROLL_SEED + eid * 13 + turn_count * 101;
          target_idx = alive_ids[rand_range(&rng, 0, alive_n - 1)];
      }
      pthread_mutex_unlock(&shm->state_mutex);




      unsigned int skip_rng = ROLL_SEED + eid * 41 + turn_count * 73;
      int skip_roll = rand_range(&skip_rng, 1, 100);




      ActionRequest req = {};
      req.submitter_kind = ENT_ENEMY;
      req.submitter_id   = eid;


      int requested_artifact = enemy_resource_probe(eid, turn_count);
      if (requested_artifact >= 0) {
          req.action = ACT_ACQUIRE_ARTIFACT;
          req.artifact_id = requested_artifact;
      } else if (target_idx < 0 || skip_roll <= 10) {
          req.action = ACT_SKIP;
      } else {
          req.action      = ACT_STRIKE;
          req.target_kind = ENT_PLAYER;
          req.target_id   = target_idx;
      }




      submit_action(shm, &req);
      turn_count++;
  }
  return NULL;
}


int main() {
  printf("[ASP] started, pid=%d\n", getpid());




  shm = attach_shm();
  if (!shm) return 1;




  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sigemptyset(&sa.sa_mask);




  // Stun notification from the arbiter.
  sa.sa_handler = asp_sigusr1;
  sa.sa_flags   = 0;           
  sigaction(SIGUSR1, &sa, NULL);




  // Clean shutdown signal from the arbiter.
  sa.sa_handler = asp_sigterm;
  sa.sa_flags   = 0;
  sigaction(SIGTERM, &sa, NULL);




  /* SIGSTOP/SIGCONT need no handler; the kernel pauses/resumes the ASP. */




  printf("[ASP] attached, spawning %d enemy threads\n", shm->active_enemies);




  pthread_t threads[MAX_ENEMIES];
  for (int i = 0; i < shm->active_enemies; i++) {
      int* arg = (int*) malloc(sizeof(int));
      *arg = i;
      pthread_create(&threads[i], NULL, enemy_thread, arg);
  }
  for (int i = 0; i < shm->active_enemies; i++)
      pthread_join(threads[i], NULL);




  printf("[ASP] all enemy threads exited\n");
  munmap(shm, sizeof(SharedState));
  return 0;
}


