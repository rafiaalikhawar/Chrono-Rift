# Chrono Rift

Chrono Rift is a Linux-based C++17 Operating Systems project: a tactical, turn-based combat simulator built around multiple processes, pthreads, POSIX shared memory, semaphores, process-shared mutexes, and POSIX signals.

The game has a graphical SFML menu and battle UI. The OS part is not just background code: process separation, synchronization, scheduling, signal handling, and deadlock detection are visible in the gameplay and UI.

## Project Members

- Syed Ahmed Haroon - 24i-0772
- Rafia Ali - 24i-0722
- Roll number seed: `240722`
- Course: CS 2006 Operating Systems, Spring 2026

## Main Features

- Separate Arbiter, Human Interface Process, Automated Strategic Process, and menu binaries.
- POSIX shared memory segment: `/chrono_rift_shm`.
- Process-shared pthread mutexes for shared state, inventory, artifacts, logs, drops, and action requests.
- POSIX unnamed semaphores for player/enemy turn handoff and action completion.
- Player and enemy worker threads.
- Stamina-based turn scheduling.
- `SIGUSR1` stun notification.
- `SIGSTOP`, `SIGCONT`, and `SIGALRM` based Ultimate ability.
- `SIGTERM` quit/shutdown path.
- Artifact wait graph with deadlock detection and resolution.
- Contiguous-slot inventory allocator with storage/swap behavior.
- SFML UI showing combat, inventory, resource graph, process/thread info, and logs.

## Repository Layout

```text
.
|-- Makefile
|-- Dockerfile
|-- requirements.txt
|-- menu.cpp                  # SFML main menu
|-- arbiter/
|   |-- arbiter.cpp           # central game authority
|   |-- shared.h              # shared memory layout
|   |-- shared_helpers.h      # shared helper functions
|   |-- inventory.h           # inventory allocator/helpers
|   `-- artifact.h            # artifact/resource helpers
|-- hip/
|   |-- game_ui.cpp           # current SFML Human Interface Process
|   `-- hip.cpp               # older terminal HIP kept for reference
|-- asp/
|   `-- asp.cpp               # enemy AI process
`-- assets/
    |-- fonts/
    |-- sprites/
    `-- music/
```

## Binaries

The Makefile builds four executables:

```text
menuu       SFML main menu
arbiterr    Arbiter process, owns gameplay state
game_uii    SFML Human Interface Process
aspp        Automated Strategic Process for enemies
```

## Build

The recommended build path is Docker, because the project needs SFML and Linux/POSIX APIs.

```bash
docker build -t chrono-rift-env .
docker run --rm -it -e DISPLAY=$DISPLAY -v "$(pwd):/app" -w /app chrono-rift-env bash
make clean && make
```

If you already have the container image and are working from Windows/WSL, mount the project into `/app` and build inside the container:

```bash
docker run --rm -it -e DISPLAY=$DISPLAY -v "$(pwd):/app" -w /app chrono-rift-env bash
make clean && make
```

An X server or WSLg is required because `menuu` and `game_uii` open SFML windows.

## Run

Start from the menu:

```bash
./menuu
```

Menu controls:

- Click `SOLO`, `DUO`, `TRIO`, or `QUAD` to select party size.
- Press `M` to toggle local multiplayer.
- Press `P` to toggle PvP mode.
- Press `Esc` to exit the menu.

You can also start the arbiter directly:

```bash
./arbiterr --party 2
./arbiterr --party 2 --multiplayer
./arbiterr --party 2 --pvp
```

The arbiter creates shared memory, starts the HIP UI process, starts the ASP process, and cleans up shared resources on exit.

## Gameplay Notes

- Players act when their stamina reaches `100`.
- Enemies act when their stamina reaches `150`.
- Player speed is based on party size: `100 / party_size`.
- Enemies are spawned with randomized stats based on the roll number seed.
- Killing `10` enemies wins the game.
- If all players die, the game is lost.
- Clicking Quit sends the quit request through the arbiter/SIGTERM path.

## OS Concepts Demonstrated

### Process Architecture

```text
menuu -> execl("./arbiterr")
arbiterr -> fork/exec game_uii
arbiterr -> fork/exec aspp
```

The arbiter owns the shared memory segment and applies gameplay changes. HIP and ASP submit actions through a shared action request channel.

### Shared Memory

All major game state lives in one POSIX shared memory segment:

```text
/chrono_rift_shm
```

The shared layout is defined in `arbiter/shared.h`.

### Synchronization

- `state_mutex` protects entity state and scheduler fields.
- `action_mutex` protects the pending action slot.
- `inv_mutex` protects active inventory and storage.
- `artifact_mutex` protects global artifact ownership and wait state.
- `drops_mutex` protects weapon drops.
- `log_mutex` protects the combat log ring buffer.
- `player_turn_sem[]` and `enemy_turn_sem[]` wake exactly one actor thread for a turn.
- `action_ready_sem` and `action_done_sem` implement the action submission handshake.

### Signals

- `SIGUSR1` is used as the stun interrupt notification.
- `SIGSTOP` suspends ASP during Ultimate.
- `SIGALRM` schedules timeout/resume behavior.
- `SIGCONT` resumes ASP after Ultimate.
- `SIGTERM` is used for clean shutdown.

### Deadlock Handling

Artifacts behave like mutually exclusive resources. The arbiter builds a wait graph from entities waiting on artifacts, detects cycles, and releases a victim's held artifacts to break the deadlock.

## Clean Build Artifacts

```bash
make clean
```

This removes:

```text
menuu arbiterr game_uii aspp
```

## Troubleshooting

- If the SFML window does not open, check that WSLg or an X server is running and that `DISPLAY` is set.
- If `shm_open` fails after a crash, rerun the arbiter; it calls `shm_unlink()` during startup.
- If Docker cannot find SFML, rebuild the image with `docker build -t chrono-rift-env .`.
- Run from the project root so the game can find `assets/fonts` and `assets/sprites`.
