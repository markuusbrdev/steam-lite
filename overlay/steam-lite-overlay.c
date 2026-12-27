/*
 * steam-lite-overlay.c
 * "Governo" / Overlay ultraleve para Gamescope (CachyOS Handheld / BC-250)
 *
 * Recursos:
 * - Consome ~6-10 MB de RAM em segundo plano.
 * - Escuta globalmente F12 / Home (BTN_MODE) para abrir o menu e PrintScreen (KEY_SYSRQ) para print.
 * - Isola inputs com EVIOCGRAB apenas enquanto o menu estiver aberto.
 * - Mantém foco no Gamescope (STEAM_GAME em :1 + GAMESCOPECTRL_BASELAYER_APPID em :0).
 * - Painel lateral em tempo real com Top 8 processos por RAM + legenda de cores + Livre/Swap.
 * - Controle de Volume (±5% / Mudo) e troca de Saída de Áudio (fone/HDMI/Bluetooth) via pactl.
 * - Captura de Screenshot com piscada na tela + notificação no canto (salva em ~/Imagens/<Jogo>
 *   e registra na galeria da Steam daquele jogo).
 * - Notificação automática no canto quando restarem < 300 MB de RAM livre (aviso de zswap).
 */

#define _GNU_SOURCE
#include <cairo/cairo-xlib.h>
#include <cairo/cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libevdev/libevdev.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#define STEAM_LITE_VERSION "0.4.0"
#define MAX_EVDEV_DEVICES 64
#define MAX_AUDIO_SINKS 16
#define MAX_PROC_GROUPS 256
#define TOP_PROCS_SHOWN 8

#define MENU_W 486
#define PANEL_GAP 14
#define RAM_PANEL_W 350
#define BASE_W (MENU_W + PANEL_GAP + RAM_PANEL_W + 8)
#define BASE_H 430
#define MENU_ITEMS 6

#define TOAST_BASE_W 370
#define TOAST_BASE_H 94

#define DEBOUNCE_MS 220
#define LOW_RAM_THRESHOLD_MB 300.0
#define LOW_RAM_COOLDOWN_MS 60000ULL

typedef struct {
    int fd;
    struct libevdev *dev;
    char path[300];
    int stick_y_dir; /* -1 up, 0 center, 1 down */
    int stick_x_dir; /* -1 left, 0 center, 1 right */
    bool start_held;
    bool l3_held;
    bool r3_held;
    bool grabbed;
    bool dead;
} InputDev;

typedef struct {
    pid_t game_pid;
    pid_t game_pgid;
    pid_t supervisor_pid;
    uint32_t focus_appid;
    bool hybrid_mode;
    char steam_gameid[64];
    char game_name[160];
    char mango_file[512];
    char game_display[32];
    char ui_display[32];
    char cgroup_procs[512];
    char screenshot_helper[512];
    char restart_flag[512];
} Config;

typedef struct {
    char name[48];
    unsigned long rss_kb;
    int count;
    bool is_game;
} ProcMemGroup;

typedef struct {
    double used_gb;
    double total_gb;
    double avail_gb;
    double swap_used_gb;
    ProcMemGroup top[TOP_PROCS_SHOWN];
    int top_count;
} RamSnapshot;

typedef struct {
    char name[192];
    char desc[128];
} AudioSink;

typedef struct {
    AudioSink sinks[MAX_AUDIO_SINKS];
    int sink_count;
    int current_idx;
    int volume_pct;
    bool muted;
    bool available;
} AudioState;

typedef enum {
    TOAST_INFO = 0,
    TOAST_SUCCESS = 1,
    TOAST_WARN = 2
} ToastStyle;

typedef struct {
    bool visible;
    ToastStyle style;
    char title[128];
    char line1[160];
    char line2[160];
    uint64_t until_ms;
} CornerToast;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static int ignore_x11_error(Display *dpy, XErrorEvent *ev) {
    (void)dpy;
    (void)ev;
    return 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool process_alive(pid_t pid) {
    if (pid <= 0) return true;
    if (kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

static bool is_helper_comm(const char *comm) {
    return strcmp(comm, "wineserver") == 0 ||
           strcmp(comm, "pressure-vessel") == 0 ||
           strcmp(comm, "srt-bwrap") == 0 ||
           strcmp(comm, "dbus-daemon") == 0 ||
           strcmp(comm, "xdg-dbus-proxy") == 0;
}

static bool cgroup_has_game_procs(const Config *cfg) {
    if (!cfg->cgroup_procs[0]) return false;
    FILE *f = fopen(cfg->cgroup_procs, "r");
    if (!f) return false;

    pid_t self = getpid();
    char line[64];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        pid_t pid = (pid_t)atoi(line);
        if (pid <= 1 || pid == self || pid == cfg->supervisor_pid) continue;

        char comm_path[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)pid);
        FILE *cf = fopen(comm_path, "r");
        if (!cf) continue;
        char comm[64] = {0};
        if (fgets(comm, sizeof(comm), cf)) {
            comm[strcspn(comm, "\r\n")] = '\0';
            if (comm[0] && !is_helper_comm(comm)) {
                found = true;
            }
        }
        fclose(cf);
        if (found) break;
    }
    fclose(f);
    return found;
}

static bool game_session_alive(const Config *cfg) {
    if (cfg->game_pid <= 0) return true;
    if (process_alive(cfg->game_pid)) return true;
    return cgroup_has_game_procs(cfg);
}

/* ---------- RAM & Processos em Segundo Plano ---------- */

static double read_avail_ram_mb(void) {
    FILE *mf = fopen("/proc/meminfo", "r");
    if (!mf) return -1.0;
    unsigned long mem_avail = 0;
    char line[256];
    while (fgets(line, sizeof(line), mf)) {
        if (sscanf(line, "MemAvailable: %lu kB", &mem_avail) == 1) break;
    }
    fclose(mf);
    return (double)mem_avail / 1024.0;
}

static int cmp_proc_group_desc(const void *a, const void *b) {
    const ProcMemGroup *pa = (const ProcMemGroup *)a;
    const ProcMemGroup *pb = (const ProcMemGroup *)b;
    if (pb->rss_kb > pa->rss_kb) return 1;
    if (pb->rss_kb < pa->rss_kb) return -1;
    return 0;
}

static bool pid_in_cgroup_file(const char *cgroup_procs, pid_t target) {
    if (!cgroup_procs || !cgroup_procs[0] || target <= 1) return false;
    FILE *f = fopen(cgroup_procs, "r");
    if (!f) return false;
    char line[64];
    bool match = false;
    while (fgets(line, sizeof(line), f)) {
        if ((pid_t)atoi(line) == target) {
            match = true;
            break;
        }
    }
    fclose(f);
    return match;
}

static void collect_ram_snapshot(const Config *cfg, RamSnapshot *snap) {
    memset(snap, 0, sizeof(*snap));

    unsigned long mem_total = 0, mem_avail = 0, swap_total = 0, swap_free = 0;
    FILE *mf = fopen("/proc/meminfo", "r");
    if (mf) {
        char line[256];
        while (fgets(line, sizeof(line), mf)) {
            if (sscanf(line, "MemTotal: %lu kB", &mem_total) == 1) continue;
            if (sscanf(line, "MemAvailable: %lu kB", &mem_avail) == 1) continue;
            if (sscanf(line, "SwapTotal: %lu kB", &swap_total) == 1) continue;
            if (sscanf(line, "SwapFree: %lu kB", &swap_free) == 1) continue;
        }
        fclose(mf);
    }
    snap->total_gb = (double)mem_total / (1024.0 * 1024.0);
    snap->avail_gb = (double)mem_avail / (1024.0 * 1024.0);
    snap->used_gb = (double)(mem_total > mem_avail ? (mem_total - mem_avail) : 0) / (1024.0 * 1024.0);
    snap->swap_used_gb = (double)(swap_total > swap_free ? (swap_total - swap_free) : 0) / (1024.0 * 1024.0);

    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return;

    ProcMemGroup groups[MAX_PROC_GROUPS];
    int group_count = 0;
    pid_t self_pid = getpid();

    struct dirent *ent;
    while ((ent = readdir(proc_dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t pid = (pid_t)atoi(ent->d_name);
        if (pid <= 1) continue;

        /* Lemos Name de /proc/<pid>/status e o Pss real de /proc/<pid>/smaps_rollup
         * (Pss divide páginas compartilhadas proporcionalmente, evitando contar libcef.so 9x no steamwebhelper) */
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
        FILE *sf = fopen(path, "r");
        if (!sf) continue;

        char name[48] = {0};
        unsigned long rss_kb = 0;
        char line[256];
        while (fgets(line, sizeof(line), sf)) {
            if (strncmp(line, "Name:", 5) == 0) {
                char *p = line + 5;
                while (*p == ' ' || *p == '\t') p++;
                p[strcspn(p, "\r\n")] = '\0';
                snprintf(name, sizeof(name), "%.47s", p);
            } else if (strncmp(line, "VmRSS:", 6) == 0) {
                sscanf(line + 6, "%lu", &rss_kb);
                break;
            }
        }
        fclose(sf);

        if (!name[0] || rss_kb < 2048) continue;

        /* Tenta ler Pss real em smaps_rollup (muito mais fiel para Chromium/steamwebhelper/Electron) */
        snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", (int)pid);
        FILE *rf = fopen(path, "r");
        if (rf) {
            unsigned long pss_kb = 0;
            while (fgets(line, sizeof(line), rf)) {
                if (strncmp(line, "Pss:", 4) == 0) {
                    if (sscanf(line + 4, "%lu", &pss_kb) == 1 && pss_kb > 0) {
                        rss_kb = pss_kb;
                    }
                    break;
                }
            }
            fclose(rf);
        }

        bool is_game = false;
        if (pid != self_pid && pid != cfg->supervisor_pid) {
            if ((cfg->game_pid > 1 && pid == cfg->game_pid) ||
                (cfg->game_pgid > 1 && getpgid(pid) == cfg->game_pgid) ||
                pid_in_cgroup_file(cfg->cgroup_procs, pid)) {
                is_game = true;
            }
        }

        int found = -1;
        for (int i = 0; i < group_count; i++) {
            if (strcmp(groups[i].name, name) == 0) {
                found = i;
                break;
            }
        }
        if (found >= 0) {
            groups[found].rss_kb += rss_kb;
            groups[found].count++;
            if (is_game) groups[found].is_game = true;
        } else if (group_count < MAX_PROC_GROUPS) {
            snprintf(groups[group_count].name, sizeof(groups[group_count].name), "%.47s", name);
            groups[group_count].rss_kb = rss_kb;
            groups[group_count].count = 1;
            groups[group_count].is_game = is_game;
            group_count++;
        }
    }
    closedir(proc_dir);

    if (group_count > 1) {
        qsort(groups, (size_t)group_count, sizeof(ProcMemGroup), cmp_proc_group_desc);
    }

    int take = group_count < TOP_PROCS_SHOWN ? group_count : TOP_PROCS_SHOWN;
    for (int i = 0; i < take; i++) {
        snap->top[i] = groups[i];
    }
    snap->top_count = take;
}

/* ---------- Áudio (Volume e Saída via PipeWire/pactl) ---------- */

static void shorten_sink_desc(const char *raw, char *out, size_t out_len) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%.127s", raw ? raw : "");
    /* Remove sufixos redundantes comuns no PipeWire/ALSA para caber bonito no menu */
    const char *strips[] = {
        " Estéreo analógico",
        " Estéreo digital",
        " Analog Stereo",
        " Digital Stereo",
        "HD-Audio Generic ",
    };
    for (size_t i = 0; i < sizeof(strips) / sizeof(strips[0]); i++) {
        char *pos = strstr(tmp, strips[i]);
        if (pos) {
            size_t slen = strlen(strips[i]);
            memmove(pos, pos + slen, strlen(pos + slen) + 1);
        }
    }
    char *start = tmp;
    while (*start == ' ') start++;
    snprintf(out, out_len, "%s", start[0] ? start : (raw ? raw : "Padrão"));
}

static void audio_refresh(AudioState *as) {
    memset(as, 0, sizeof(*as));
    as->current_idx = -1;

    char def_sink[192] = {0};
    FILE *fp = popen("pactl get-default-sink 2>/dev/null", "r");
    if (fp) {
        if (fgets(def_sink, sizeof(def_sink), fp)) {
            def_sink[strcspn(def_sink, "\r\n")] = '\0';
        }
        pclose(fp);
    }

    fp = popen("LC_ALL=C pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null", "r");
    if (fp) {
        char buf[512] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            char *pct = strchr(buf, '%');
            if (pct) {
                char *p = pct - 1;
                while (p > buf && isdigit((unsigned char)*p)) p--;
                if (!isdigit((unsigned char)*p)) p++;
                as->volume_pct = atoi(p);
                if (as->volume_pct < 0) as->volume_pct = 0;
                if (as->volume_pct > 150) as->volume_pct = 150;
                as->available = true;
            }
        }
        pclose(fp);
    }

    fp = popen("LC_ALL=C pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null", "r");
    if (fp) {
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            if (strstr(buf, "yes") != NULL) as->muted = true;
        }
        pclose(fp);
    }

    fp = popen("LC_ALL=C pactl list sinks 2>/dev/null", "r");
    if (fp) {
        char line[512];
        char cur_name[192] = {0};
        char cur_desc[128] = {0};
        while (fgets(line, sizeof(line), fp)) {
            line[strcspn(line, "\r\n")] = '\0';
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "Name:", 5) == 0) {
                char *v = p + 5;
                while (*v == ' ' || *v == '\t') v++;
                snprintf(cur_name, sizeof(cur_name), "%.191s", v);
                cur_desc[0] = '\0';
            } else if (strncmp(p, "Description:", 12) == 0 && cur_name[0]) {
                char *v = p + 12;
                while (*v == ' ' || *v == '\t') v++;
                shorten_sink_desc(v, cur_desc, sizeof(cur_desc));
                if (as->sink_count < MAX_AUDIO_SINKS) {
                    snprintf(as->sinks[as->sink_count].name, sizeof(as->sinks[0].name), "%.191s", cur_name);
                    snprintf(as->sinks[as->sink_count].desc, sizeof(as->sinks[0].desc), "%.127s", cur_desc);
                    if (def_sink[0] && strcmp(cur_name, def_sink) == 0) {
                        as->current_idx = as->sink_count;
                    }
                    as->sink_count++;
                    as->available = true;
                }
                cur_name[0] = '\0';
            }
        }
        pclose(fp);
    }

    if (as->current_idx < 0 && as->sink_count > 0) {
        as->current_idx = 0;
    }
}

static void run_cmd_quiet(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execvp(argv[0], argv);
        _exit(127);
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
}

static void audio_adjust_volume(AudioState *as, int delta) {
    if (!as->available) return;
    int next = as->volume_pct + delta;
    if (next < 0) next = 0;
    if (next > 100) next = 100;
    char pct_arg[16];
    snprintf(pct_arg, sizeof(pct_arg), "%d%%", next);
    if (as->muted && delta > 0) {
        char *unmute_argv[] = { "pactl", "set-sink-mute", "@DEFAULT_SINK@", "0", NULL };
        run_cmd_quiet(unmute_argv);
        as->muted = false;
    }
    char *vol_argv[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", pct_arg, NULL };
    run_cmd_quiet(vol_argv);
    as->volume_pct = next;
}

static void audio_toggle_mute(AudioState *as) {
    if (!as->available) return;
    char *argv[] = { "pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", NULL };
    run_cmd_quiet(argv);
    as->muted = !as->muted;
}

static void audio_cycle_sink(AudioState *as, int dir) {
    if (!as->available || as->sink_count < 2) return;
    int next = (as->current_idx + dir + as->sink_count) % as->sink_count;
    const char *sink_name = as->sinks[next].name;

    char *set_argv[] = { "pactl", "set-default-sink", (char *)sink_name, NULL };
    run_cmd_quiet(set_argv);

    /* Move streams ativos do jogo imediatamente para a nova saída */
    FILE *fp = popen("pactl list short sink-inputs 2>/dev/null", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            int input_id = atoi(line);
            if (input_id > 0) {
                char id_str[32];
                snprintf(id_str, sizeof(id_str), "%d", input_id);
                char *mv_argv[] = { "pactl", "move-sink-input", id_str, (char *)sink_name, NULL };
                run_cmd_quiet(mv_argv);
            }
        }
        pclose(fp);
    }

    as->current_idx = next;
    /* Atualiza volume/mute do novo dispositivo selecionado */
    audio_refresh(as);
}

/* ---------- MangoHud (mangoapp) ---------- */

static bool is_mangohud_enabled(const char *path) {
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[512] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return false;
    return strstr(buf, "no_display") == NULL;
}

static bool toggle_mangohud(const char *path) {
    if (!path || !path[0]) return false;
    bool currently_on = is_mangohud_enabled(path);
    FILE *f = fopen(path, "w");
    if (!f) return false;
    if (currently_on) {
        fprintf(f, "no_display\n");
    } else {
        fprintf(f,
                "legacy_layout=0\n"
                "horizontal\n"
                "gpu_stats\n"
                "gpu_temp\n"
                "cpu_stats\n"
                "cpu_temp\n"
                "ram\n"
                "vram\n"
                "fps\n"
                "frametime=0\n"
                "font_size=22\n"
                "background_alpha=0.45\n"
                "position=top-left\n");
    }
    fflush(f);
    fclose(f);
    return !currently_on;
}

/* ---------- Close Game (PGID + Cgroup) ---------- */

static void signal_cgroup_game_procs(const Config *cfg, int sig) {
    if (!cfg->cgroup_procs[0]) return;
    FILE *f = fopen(cfg->cgroup_procs, "r");
    if (!f) return;
    pid_t self = getpid();
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        pid_t pid = (pid_t)atoi(line);
        if (pid <= 1 || pid == self || pid == cfg->supervisor_pid) continue;
        kill(pid, sig);
    }
    fclose(f);
}

static void signal_descendants(pid_t root_pid, pid_t self, pid_t supervisor, int sig) {
    if (root_pid <= 1) return;
    pid_t pids[512];
    pid_t ppids[512];
    int count = 0;

    DIR *dir = opendir("/proc");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < 512) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t p = (pid_t)atoi(ent->d_name);
        if (p <= 1 || p == self || p == supervisor) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/status", (int)p);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char line[128];
        pid_t pp = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "PPid:", 5) == 0) {
                pp = (pid_t)atoi(line + 5);
                break;
            }
        }
        fclose(f);
        pids[count] = p;
        ppids[count] = pp;
        count++;
    }
    closedir(dir);

    bool marked[512] = {0};
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < count; i++) {
            if (marked[i]) continue;
            if (ppids[i] == root_pid) {
                marked[i] = true;
                changed = true;
                continue;
            }
            for (int j = 0; j < count; j++) {
                if (marked[j] && ppids[i] == pids[j]) {
                    marked[i] = true;
                    changed = true;
                    break;
                }
            }
        }
    }
    for (int i = 0; i < count; i++) {
        if (marked[i]) kill(pids[i], sig);
    }
}

static void terminate_game(const Config *cfg) {
    pid_t self = getpid();
    if (cfg->game_pgid > 1) kill(-cfg->game_pgid, SIGTERM);
    if (cfg->game_pid > 1) {
        signal_descendants(cfg->game_pid, self, cfg->supervisor_pid, SIGTERM);
        kill(cfg->game_pid, SIGTERM);
    }
    signal_cgroup_game_procs(cfg, SIGTERM);

    for (int i = 0; i < 30; i++) {
        if (!game_session_alive(cfg)) return;
        usleep(100000);
    }

    if (cfg->game_pgid > 1) kill(-cfg->game_pgid, SIGKILL);
    if (cfg->game_pid > 1) {
        signal_descendants(cfg->game_pid, self, cfg->supervisor_pid, SIGKILL);
        kill(cfg->game_pid, SIGKILL);
    }
    signal_cgroup_game_procs(cfg, SIGKILL);
}

/* ---------- evdev Device Management + EVIOCGRAB ---------- */

static bool device_already_open(InputDev *devs, int count, const char *path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(devs[i].path, path) == 0) return true;
    }
    return false;
}

static bool is_relevant_device(struct libevdev *dev) {
    return libevdev_has_event_code(dev, EV_KEY, KEY_F12) ||
           libevdev_has_event_code(dev, EV_KEY, KEY_SYSRQ) ||
           libevdev_has_event_code(dev, EV_KEY, BTN_MODE) ||
           libevdev_has_event_code(dev, EV_KEY, BTN_SOUTH) ||
           libevdev_has_event_code(dev, EV_KEY, BTN_DPAD_UP);
}

static void set_device_grab(InputDev *d, bool grab) {
    if (d->dead || d->grabbed == grab) return;
    if (ioctl(d->fd, EVIOCGRAB, grab ? 1 : 0) == 0) {
        d->grabbed = grab;
    } else if (!grab) {
        d->grabbed = false;
    }
}

static void set_all_devices_grab(InputDev *devs, int count, bool grab) {
    for (int i = 0; i < count; i++) {
        set_device_grab(&devs[i], grab);
    }
}

static void scan_input_devices(InputDev *devs, int *count, bool currently_visible) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && *count < MAX_EVDEV_DEVICES) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        if (device_already_open(devs, *count, path)) continue;

        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        struct libevdev *dev = NULL;
        if (libevdev_new_from_fd(fd, &dev) < 0) {
            close(fd);
            continue;
        }
        if (!is_relevant_device(dev)) {
            libevdev_free(dev);
            close(fd);
            continue;
        }
        InputDev *slot = &devs[*count];
        memset(slot, 0, sizeof(*slot));
        slot->fd = fd;
        slot->dev = dev;
        snprintf(slot->path, sizeof(slot->path), "%s", path);
        if (currently_visible) {
            set_device_grab(slot, true);
        }
        (*count)++;
    }
    closedir(dir);
}

static void compact_dead_devices(InputDev *devs, int *count) {
    int dst = 0;
    for (int i = 0; i < *count; i++) {
        if (devs[i].dead) {
            if (devs[i].grabbed) {
                ioctl(devs[i].fd, EVIOCGRAB, 0);
            }
            libevdev_free(devs[i].dev);
            close(devs[i].fd);
        } else {
            if (dst != i) {
                devs[dst] = devs[i];
            }
            dst++;
        }
    }
    *count = dst;
}

static void close_all_devices(InputDev *devs, int *count) {
    for (int i = 0; i < *count; i++) {
        if (devs[i].grabbed) {
            ioctl(devs[i].fd, EVIOCGRAB, 0);
        }
        libevdev_free(devs[i].dev);
        close(devs[i].fd);
    }
    *count = 0;
}

/* ---------- X11 Gamescope Windows (Menu + Corner Toast + Screen Flash) ---------- */

typedef struct {
    Display *dpy;
    Visual *vis;
    Colormap cmap;
    int screen_w;
    int screen_h;
    double scale;

    Window win;
    int win_w;
    int win_h;
    bool visible;

    Window toast_win;
    int toast_w;
    int toast_h;
    bool toast_mapped;

    Window flash_win;

    cairo_surface_t *menu_buf;
    cairo_surface_t *toast_buf;

    Atom atom_external_overlay;
    Atom atom_no_focus;
    Atom atom_baselayer_appid;
} OverlayWin;

static Window create_overlay_xwin(Display *dpy, Window root, Visual *vis, int depth,
                                  Colormap cmap, int x, int y, int w, int h, const char *title) {
    XSetWindowAttributes attrs;
    memset(&attrs, 0, sizeof(attrs));
    attrs.colormap = cmap;
    attrs.background_pixel = 0;
    attrs.border_pixel = 0;
    attrs.override_redirect = True;
    attrs.event_mask = ExposureMask;
    Window win = XCreateWindow(dpy, root, x, y, (unsigned int)w, (unsigned int)h, 0,
                               depth, InputOutput, vis,
                               CWColormap | CWBackPixel | CWBorderPixel | CWOverrideRedirect | CWEventMask,
                               &attrs);
    XStoreName(dpy, win, title);
    return win;
}

static bool init_overlay_window(OverlayWin *ow) {
    memset(ow, 0, sizeof(*ow));
    const char *disp_name = getenv("DISPLAY");
    if (!disp_name || !disp_name[0]) disp_name = ":0";

    ow->dpy = XOpenDisplay(disp_name);
    if (!ow->dpy) {
        fprintf(stderr, "steam-lite-overlay: falha ao abrir display X '%s'\n", disp_name);
        return false;
    }

    int screen = DefaultScreen(ow->dpy);
    Window root = RootWindow(ow->dpy, screen);
    ow->screen_w = DisplayWidth(ow->dpy, screen);
    ow->screen_h = DisplayHeight(ow->dpy, screen);

    double scale = 1.0;
    if (ow->screen_h >= 1800) {
        scale = 1.65;
    } else if (ow->screen_h >= 1300) {
        scale = 1.25;
    }
    ow->scale = scale;

    ow->win_w = (int)(BASE_W * scale);
    ow->win_h = (int)(BASE_H * scale);
    if (ow->win_w > ow->screen_w - 40) ow->win_w = ow->screen_w - 40;
    if (ow->win_h > ow->screen_h - 40) ow->win_h = ow->screen_h - 40;

    ow->toast_w = (int)(TOAST_BASE_W * scale);
    ow->toast_h = (int)(TOAST_BASE_H * scale);

    XVisualInfo vinfo;
    int depth;
    if (XMatchVisualInfo(ow->dpy, screen, 32, TrueColor, &vinfo)) {
        ow->vis = vinfo.visual;
        depth = vinfo.depth;
    } else {
        ow->vis = DefaultVisual(ow->dpy, screen);
        depth = DefaultDepth(ow->dpy, screen);
    }

    ow->cmap = XCreateColormap(ow->dpy, root, ow->vis, AllocNone);

    int mx = (ow->screen_w - ow->win_w) / 2;
    int my = (ow->screen_h - ow->win_h) / 2;
    ow->win = create_overlay_xwin(ow->dpy, root, ow->vis, depth, ow->cmap,
                                  mx, my, ow->win_w, ow->win_h, "Decky Lite Overlay");

    int margin = (int)(24 * scale);
    int tx = ow->screen_w - ow->toast_w - margin;
    int ty = margin;
    ow->toast_win = create_overlay_xwin(ow->dpy, root, ow->vis, depth, ow->cmap,
                                        tx, ty, ow->toast_w, ow->toast_h, "Decky Lite Notification");

    ow->flash_win = create_overlay_xwin(ow->dpy, root, ow->vis, depth, ow->cmap,
                                        0, 0, ow->screen_w, ow->screen_h, "Decky Lite Flash");

    ow->menu_buf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ow->win_w, ow->win_h);
    ow->toast_buf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ow->toast_w, ow->toast_h);

    ow->atom_external_overlay = XInternAtom(ow->dpy, "GAMESCOPE_EXTERNAL_OVERLAY", False);
    ow->atom_no_focus = XInternAtom(ow->dpy, "GAMESCOPE_NO_FOCUS", False);
    ow->atom_baselayer_appid = XInternAtom(ow->dpy, "GAMESCOPECTRL_BASELAYER_APPID", False);
    return true;
}

static void map_gamescope_overlay_win(OverlayWin *ow, Window w, bool no_focus) {
    /* Usa APENAS GAMESCOPE_EXTERNAL_OVERLAY (igual ao mangoapp): setar STEAM_OVERLAY junto
     * fazia o Gamescope 3.17 compor a janela em duas camadas (duplicada + flicker). */
    uint32_t one = 1;
    XChangeProperty(ow->dpy, w, ow->atom_external_overlay, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&one, 1);
    if (no_focus) {
        XChangeProperty(ow->dpy, w, ow->atom_no_focus, XA_CARDINAL, 32,
                        PropModeReplace, (unsigned char *)&one, 1);
    }
    XMapRaised(ow->dpy, w);
    XSync(ow->dpy, False);
}

static void unmap_gamescope_overlay_win(OverlayWin *ow, Window w) {
    XUnmapWindow(ow->dpy, w);
    XDeleteProperty(ow->dpy, w, ow->atom_external_overlay);
    XDeleteProperty(ow->dpy, w, ow->atom_no_focus);
    XSync(ow->dpy, False);
}

static void show_overlay(OverlayWin *ow, InputDev *devs, int dev_count) {
    if (ow->visible) return;
    /* Aguarda brevemente o UP dos botões do atalho chegar à Steam/jogo antes de aplicar EVIOCGRAB,
     * evitando que algum botão fique "preso" (stuck held) no Steam Input. */
    usleep(130000);
    set_all_devices_grab(devs, dev_count, true);
    map_gamescope_overlay_win(ow, ow->win, true);
    ow->visible = true;
}

static void hide_overlay(OverlayWin *ow, InputDev *devs, int dev_count) {
    if (!ow->visible) return;
    unmap_gamescope_overlay_win(ow, ow->win);
    ow->visible = false;
    usleep(90000);
    set_all_devices_grab(devs, dev_count, false);
}

static void do_screen_flash(OverlayWin *ow) {
    map_gamescope_overlay_win(ow, ow->flash_win, true);
    cairo_surface_t *surf = cairo_xlib_surface_create(ow->dpy, ow->flash_win, ow->vis,
                                                      ow->screen_w, ow->screen_h);
    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.48);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    XSync(ow->dpy, False);
    usleep(90000);
    unmap_gamescope_overlay_win(ow, ow->flash_win);
}

static void destroy_overlay(OverlayWin *ow) {
    if (!ow->dpy) return;
    if (ow->visible) unmap_gamescope_overlay_win(ow, ow->win);
    if (ow->toast_mapped) unmap_gamescope_overlay_win(ow, ow->toast_win);
    unmap_gamescope_overlay_win(ow, ow->flash_win);
    if (ow->menu_buf) { cairo_surface_destroy(ow->menu_buf); ow->menu_buf = NULL; }
    if (ow->toast_buf) { cairo_surface_destroy(ow->toast_buf); ow->toast_buf = NULL; }
    XDestroyWindow(ow->dpy, ow->win);
    XDestroyWindow(ow->dpy, ow->toast_win);
    XDestroyWindow(ow->dpy, ow->flash_win);
    XFreeColormap(ow->dpy, ow->cmap);
    XCloseDisplay(ow->dpy);
    ow->dpy = NULL;
}

static void sync_gamescope_focus(OverlayWin *ow, Display *game_dpy, Atom atom_steam_game, const Config *cfg) {
    if (cfg->focus_appid == 0 || ow->visible) return;

    uint32_t appid_val = cfg->focus_appid;
    if (game_dpy && atom_steam_game != None) {
        Window root = DefaultRootWindow(game_dpy);
        Window ret_root = None, ret_parent = None;
        Window *children = NULL;
        unsigned int nchildren = 0;
        if (XQueryTree(game_dpy, root, &ret_root, &ret_parent, &children, &nchildren) && children) {
            for (unsigned int i = 0; i < nchildren; i++) {
                XWindowAttributes wa;
                if (!XGetWindowAttributes(game_dpy, children[i], &wa)) continue;
                if (wa.map_state != IsViewable || wa.width < 64 || wa.height < 64) continue;

                Atom actual_type = None;
                int actual_format = 0;
                unsigned long nitems = 0, bytes_after = 0;
                unsigned char *prop = NULL;
                uint32_t existing = 0;
                if (XGetWindowProperty(game_dpy, children[i], atom_steam_game, 0, 1, False,
                                       XA_CARDINAL, &actual_type, &actual_format,
                                       &nitems, &bytes_after, &prop) == Success && prop) {
                    if (nitems >= 1 && actual_format == 32) {
                        existing = (uint32_t)(*(unsigned long *)prop);
                    }
                    XFree(prop);
                }
                if (existing == 0) {
                    unsigned long v = (unsigned long)appid_val;
                    XChangeProperty(game_dpy, children[i], atom_steam_game, XA_CARDINAL, 32,
                                    PropModeReplace, (unsigned char *)&v, 1);
                }
            }
            XFree(children);
            XFlush(game_dpy);
        }
    }

    Window ui_root = DefaultRootWindow(ow->dpy);
    unsigned long base_v = (unsigned long)appid_val;
    XChangeProperty(ow->dpy, ui_root, ow->atom_baselayer_appid, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&base_v, 1);
    XFlush(ow->dpy);
}

/* ---------- Cairo UI Drawing ---------- */

static void draw_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -90 * deg, 0 * deg);
    cairo_arc(cr, x + w - r, y + h - r, r, 0 * deg, 90 * deg);
    cairo_arc(cr, x + r, y + h - r, r, 90 * deg, 180 * deg);
    cairo_arc(cr, x + r, y + r, r, 180 * deg, 270 * deg);
    cairo_close_path(cr);
}

static void format_mem_size(unsigned long rss_kb, char *buf, size_t len) {
    double mb = (double)rss_kb / 1024.0;
    if (mb >= 1024.0) {
        snprintf(buf, len, "%.2f GB", mb / 1024.0);
    } else {
        snprintf(buf, len, "%.0f MB", mb);
    }
}

static void blit_surface_to_window(Display *dpy, Window win, Visual *vis,
                                   cairo_surface_t *backbuf, int w, int h) {
    cairo_surface_t *xsurf = cairo_xlib_surface_create(dpy, win, vis, w, h);
    cairo_t *xcr = cairo_create(xsurf);
    cairo_set_operator(xcr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(xcr, backbuf, 0, 0);
    cairo_paint(xcr);
    cairo_destroy(xcr);
    cairo_surface_destroy(xsurf);
    XSync(dpy, False);
}

static void render_corner_toast(OverlayWin *ow, const CornerToast *ct) {
    if (!ct->visible || !ow->toast_buf) return;

    /* Desenha tudo no backbuffer em memória primeiro (zero flicker) */
    cairo_t *cr = cairo_create(ow->toast_buf);

    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double sx = (double)ow->toast_w / (double)TOAST_BASE_W;
    double sy = (double)ow->toast_h / (double)TOAST_BASE_H;
    cairo_scale(cr, sx, sy);

    draw_rounded_rect(cr, 3, 3, TOAST_BASE_W - 6, TOAST_BASE_H - 6, 13);
    cairo_set_source_rgba(cr, 0.08, 0.10, 0.14, 0.95);
    cairo_fill_preserve(cr);

    if (ct->style == TOAST_WARN) {
        cairo_set_source_rgba(cr, 0.95, 0.45, 0.22, 0.90);
    } else if (ct->style == TOAST_SUCCESS) {
        cairo_set_source_rgba(cr, 0.34, 0.84, 0.58, 0.85);
    } else {
        cairo_set_source_rgba(cr, 0.28, 0.56, 0.96, 0.85);
    }
    cairo_set_line_width(cr, 2.0);
    cairo_stroke(cr);

    /* Bolinha de status */
    cairo_arc(cr, 20, 24, 5.0, 0, 2 * M_PI);
    if (ct->style == TOAST_WARN) {
        cairo_set_source_rgb(cr, 0.98, 0.56, 0.22);
    } else if (ct->style == TOAST_SUCCESS) {
        cairo_set_source_rgb(cr, 0.38, 0.88, 0.60);
    } else {
        cairo_set_source_rgb(cr, 0.36, 0.68, 0.98);
    }
    cairo_fill(cr);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 14);
    cairo_set_source_rgb(cr, 0.96, 0.98, 1.0);
    cairo_move_to(cr, 34, 29);
    cairo_show_text(cr, ct->title);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 12);
    cairo_set_source_rgb(cr, 0.80, 0.85, 0.92);
    cairo_move_to(cr, 16, 54);
    cairo_show_text(cr, ct->line1);

    if (ct->line2[0]) {
        cairo_set_font_size(cr, 11.5);
        if (ct->style == TOAST_WARN) {
            cairo_set_source_rgb(cr, 0.98, 0.78, 0.42);
        } else {
            cairo_set_source_rgb(cr, 0.52, 0.86, 0.66);
        }
        cairo_move_to(cr, 16, 74);
        cairo_show_text(cr, ct->line2);
    }

    cairo_destroy(cr);

    if (!ow->toast_mapped) {
        map_gamescope_overlay_win(ow, ow->toast_win, true);
        ow->toast_mapped = true;
    }
    blit_surface_to_window(ow->dpy, ow->toast_win, ow->vis, ow->toast_buf, ow->toast_w, ow->toast_h);
}

static void show_corner_toast(OverlayWin *ow, CornerToast *ct, ToastStyle style,
                              const char *title, const char *line1, const char *line2,
                              uint64_t duration_ms) {
    ct->visible = true;
    ct->style = style;
    snprintf(ct->title, sizeof(ct->title), "%s", title ? title : "");
    snprintf(ct->line1, sizeof(ct->line1), "%s", line1 ? line1 : "");
    snprintf(ct->line2, sizeof(ct->line2), "%s", line2 ? line2 : "");
    ct->until_ms = now_ms() + duration_ms;
    render_corner_toast(ow, ct);
}

static void hide_corner_toast(OverlayWin *ow, CornerToast *ct) {
    ct->visible = false;
    if (ow->toast_mapped) {
        unmap_gamescope_overlay_win(ow, ow->toast_win);
        ow->toast_mapped = false;
    }
}

static void render_overlay(const OverlayWin *ow, const Config *cfg, const AudioState *audio,
                           int selected, bool mango_on, const char *toast) {
    if (!ow->menu_buf) return;
    RamSnapshot snap;
    collect_ram_snapshot(cfg, &snap);

    /* Renderiza todo o menu no backbuffer em memória (elimina 100% do flicker no Gamescope) */
    cairo_t *cr = cairo_create(ow->menu_buf);

    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double sx = (double)ow->win_w / (double)BASE_W;
    double sy = (double)ow->win_h / (double)BASE_H;
    cairo_scale(cr, sx, sy);

    /* ==================== CARD ESQUERDO: MENU PRINCIPAL ==================== */
    double mx = 4.0, my = 4.0, mw = (double)MENU_W, mh = (double)(BASE_H - 8);
    draw_rounded_rect(cr, mx, my, mw, mh, 16);
    cairo_set_source_rgba(cr, 0.08, 0.10, 0.14, 0.95);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.28, 0.56, 0.96, 0.72);
    cairo_set_line_width(cr, 2.0);
    cairo_stroke(cr);

    /* Cabeçalho */
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 20);
    cairo_set_source_rgb(cr, 0.95, 0.97, 1.0);
    cairo_move_to(cr, mx + 22, my + 36);
    cairo_show_text(cr, "DECKY LITE");

    /* RAM total no topo direito */
    char ram_buf[64];
    snprintf(ram_buf, sizeof(ram_buf), "RAM %.1f / %.1f GB", snap.used_gb, snap.total_gb);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 13);
    cairo_set_source_rgb(cr, 0.45, 0.88, 0.62);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, ram_buf, &ext);
    cairo_move_to(cr, mx + mw - 22 - ext.width, my + 34);
    cairo_show_text(cr, ram_buf);

    /* Subtítulo */
    char sub_buf[200];
    if (cfg->hybrid_mode) {
        snprintf(sub_buf, sizeof(sub_buf), "%s  •  Modo Híbrido (Steam ativa)",
                 cfg->game_name[0] ? cfg->game_name : "Decky Lite");
    } else {
        snprintf(sub_buf, sizeof(sub_buf), "%s",
                 cfg->game_name[0] ? cfg->game_name : "Modo Completo (Steam + Decky desligados)");
    }
    cairo_set_font_size(cr, 13);
    cairo_set_source_rgb(cr, 0.66, 0.72, 0.80);
    cairo_move_to(cr, mx + 22, my + 58);
    cairo_show_text(cr, sub_buf);

    /* Divisor */
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, mx + 20, my + 72);
    cairo_line_to(cr, mx + mw - 20, my + 72);
    cairo_stroke(cr);

    /* Textos dinâmicos dos itens */
    char vol_label[64];
    if (!audio->available) {
        snprintf(vol_label, sizeof(vol_label), "Volume: Indisponível");
    } else if (audio->muted) {
        snprintf(vol_label, sizeof(vol_label), "Volume: MUDO (%d%%)", audio->volume_pct);
    } else {
        snprintf(vol_label, sizeof(vol_label), "Volume: %d%%", audio->volume_pct);
    }

    char sink_label[96];
    if (!audio->available || audio->sink_count == 0) {
        snprintf(sink_label, sizeof(sink_label), "Saída: Indisponível");
    } else {
        const char *d = audio->sinks[audio->current_idx].desc;
        if (strlen(d) > 25) {
            snprintf(sink_label, sizeof(sink_label), "Saída: %.24s...", d);
        } else {
            snprintf(sink_label, sizeof(sink_label), "Saída: %s", d);
        }
    }

    char mango_label[64];
    if (!cfg->mango_file[0]) {
        snprintf(mango_label, sizeof(mango_label), "MangoHud: Indisponível");
    } else {
        snprintf(mango_label, sizeof(mango_label), "MangoHud: %s", mango_on ? "ATIVADO" : "DESATIVADO");
    }

    const char *labels[MENU_ITEMS] = {
        "Continuar Jogo",
        vol_label,
        sink_label,
        mango_label,
        "Tirar Screenshot (PrintScr)",
        "Fechar Jogo e Voltar para a Steam"
    };

    double item_y = my + 84;
    double item_h = 44;
    double item_gap = 8;

    for (int i = 0; i < MENU_ITEMS; i++) {
        bool is_sel = (i == selected);
        draw_rounded_rect(cr, mx + 20, item_y, mw - 40, item_h, 10);
        if (is_sel) {
            if (i == MENU_ITEMS - 1) {
                cairo_set_source_rgba(cr, 0.82, 0.22, 0.25, 0.94);
            } else {
                cairo_set_source_rgba(cr, 0.19, 0.47, 0.92, 0.96);
            }
            cairo_fill(cr);
        } else {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.06);
            cairo_fill(cr);
        }

        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                               is_sel ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 15);
        cairo_set_source_rgb(cr, is_sel ? 1.0 : 0.86, is_sel ? 1.0 : 0.90, is_sel ? 1.0 : 0.95);
        cairo_move_to(cr, mx + 36, item_y + 27);
        cairo_show_text(cr, labels[i]);

        /* Setas laterais indicando ajuste horizontal para Volume e Saída de Áudio */
        if ((i == 1 && audio->available) || (i == 2 && audio->sink_count > 1)) {
            const char *hint = (i == 1) ? "< - / + >" : "< Trocar >";
            cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 12);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, is_sel ? 0.92 : 0.45);
            cairo_text_extents_t hext;
            cairo_text_extents(cr, hint, &hext);
            cairo_move_to(cr, mx + mw - 36 - hext.width, item_y + 26);
            cairo_show_text(cr, hint);
        }

        item_y += item_h + item_gap;
    }

    /* Toast interno ou rodapé */
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11.5);
    if (toast && toast[0]) {
        cairo_set_source_rgb(cr, 0.98, 0.82, 0.35);
        cairo_move_to(cr, mx + 22, my + mh - 14);
        cairo_show_text(cr, toast);
    } else {
        cairo_set_source_rgb(cr, 0.56, 0.62, 0.70);
        cairo_move_to(cr, mx + 22, my + mh - 14);
        cairo_show_text(cr, cfg->hybrid_mode
                                ? "[A] Confirmar   [< / >] Áudio   [Start+L3 / F12] Menu"
                                : "[A] Confirmar   [< / >] Ajustar Áudio   [B / Home] Voltar");
    }

    /* ==================== CARD DIREITO: TOP RAM + LEGENDA ==================== */
    double rx = mx + mw + PANEL_GAP, ry = my, rw = (double)RAM_PANEL_W, rh = mh;
    draw_rounded_rect(cr, rx, ry, rw, rh, 16);
    cairo_set_source_rgba(cr, 0.08, 0.10, 0.14, 0.95);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.34, 0.78, 0.56, 0.55);
    cairo_set_line_width(cr, 1.8);
    cairo_stroke(cr);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 15);
    cairo_set_source_rgb(cr, 0.94, 0.97, 1.0);
    cairo_move_to(cr, rx + 18, ry + 34);
    cairo_show_text(cr, "CONSUMO DE RAM");

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11.5);
    cairo_set_source_rgb(cr, 0.60, 0.67, 0.75);
    cairo_move_to(cr, rx + 18, ry + 54);
    cairo_show_text(cr, "Maiores processos em segundo plano");

    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, rx + 16, ry + 66);
    cairo_line_to(cr, rx + rw - 16, ry + 66);
    cairo_stroke(cr);

    double row_y = ry + 88;
    double row_step = 32.0;
    double bar_w = rw - 36.0;
    double total_kb = snap.total_gb * 1024.0 * 1024.0;
    if (total_kb < 1.0) total_kb = 1.0;

    for (int i = 0; i < snap.top_count; i++) {
        const ProcMemGroup *g = &snap.top[i];
        char label[64];
        if (g->count > 1) {
            snprintf(label, sizeof(label), "%.17s (x%d)", g->name, g->count);
        } else {
            snprintf(label, sizeof(label), "%.22s", g->name);
        }

        char size_str[32];
        format_mem_size(g->rss_kb, size_str, sizeof(size_str));

        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
                               g->is_game ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 12.5);
        if (g->is_game) {
            cairo_set_source_rgb(cr, 0.45, 0.76, 1.0);
        } else if (g->rss_kb >= 512UL * 1024UL) {
            cairo_set_source_rgb(cr, 0.98, 0.76, 0.36);
        } else {
            cairo_set_source_rgb(cr, 0.86, 0.90, 0.95);
        }
        cairo_move_to(cr, rx + 18, row_y);
        cairo_show_text(cr, label);

        cairo_text_extents_t sext;
        cairo_text_extents(cr, size_str, &sext);
        cairo_move_to(cr, rx + rw - 18 - sext.width, row_y);
        cairo_show_text(cr, size_str);

        double frac = (double)g->rss_kb / total_kb;
        if (frac > 1.0) frac = 1.0;
        double fill_w = frac * bar_w;
        if (fill_w < 4.0) fill_w = 4.0;

        draw_rounded_rect(cr, rx + 18, row_y + 6, bar_w, 4.5, 2.2);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.08);
        cairo_fill(cr);

        draw_rounded_rect(cr, rx + 18, row_y + 6, fill_w, 4.5, 2.2);
        if (g->is_game) {
            cairo_set_source_rgba(cr, 0.28, 0.62, 0.98, 0.92);
        } else if (g->rss_kb >= 512UL * 1024UL) {
            cairo_set_source_rgba(cr, 0.95, 0.64, 0.22, 0.90);
        } else {
            cairo_set_source_rgba(cr, 0.36, 0.82, 0.58, 0.82);
        }
        cairo_fill(cr);

        row_y += row_step;
    }

    /* Divisor do rodapé do painel de RAM */
    double leg_div_y = ry + rh - 56;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, rx + 16, leg_div_y);
    cairo_line_to(cr, rx + rw - 16, leg_div_y);
    cairo_stroke(cr);

    /* Legenda de cores */
    double leg_y = ry + rh - 36;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11);

    /* Azul: Jogo */
    cairo_arc(cr, rx + 22, leg_y - 4, 4.0, 0, 2 * M_PI);
    cairo_set_source_rgb(cr, 0.35, 0.68, 1.0);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.72, 0.78, 0.86);
    cairo_move_to(cr, rx + 31, leg_y);
    cairo_show_text(cr, "Jogo");

    /* Âmbar: >512 MB */
    cairo_arc(cr, rx + 96, leg_y - 4, 4.0, 0, 2 * M_PI);
    cairo_set_source_rgb(cr, 0.96, 0.68, 0.26);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.72, 0.78, 0.86);
    cairo_move_to(cr, rx + 105, leg_y);
    cairo_show_text(cr, ">512 MB (alto)");

    /* Verde: Sistema */
    cairo_arc(cr, rx + 228, leg_y - 4, 4.0, 0, 2 * M_PI);
    cairo_set_source_rgb(cr, 0.36, 0.82, 0.58);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 0.72, 0.78, 0.86);
    cairo_move_to(cr, rx + 237, leg_y);
    cairo_show_text(cr, "Sistema");

    /* Rodapé Livre / Swap */
    char foot_buf[96];
    snprintf(foot_buf, sizeof(foot_buf), "Livre: %.1f GB    |    Swap/zswap: %.1f GB",
             snap.avail_gb, snap.swap_used_gb);
    cairo_set_font_size(cr, 11.5);
    if (snap.avail_gb * 1024.0 < LOW_RAM_THRESHOLD_MB) {
        cairo_set_source_rgb(cr, 0.98, 0.56, 0.24);
    } else {
        cairo_set_source_rgb(cr, 0.56, 0.62, 0.70);
    }
    cairo_move_to(cr, rx + 18, ry + rh - 14);
    cairo_show_text(cr, foot_buf);

    cairo_destroy(cr);

    /* Copia o frame pronto de uma única vez para a janela X11 (blit atômico) */
    blit_surface_to_window(ow->dpy, ow->win, ow->vis, ow->menu_buf, ow->win_w, ow->win_h);
}

/* ---------- Screenshot (Flash + Helper Python + Corner Toast) ---------- */

static void extract_json_str(const char *json, const char *key, char *out, size_t out_len) {
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_len) {
        if (*p == '\\' && p[1]) {
            p++;
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static bool extract_json_bool(const char *json, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    return strncmp(p, "true", 4) == 0;
}

static void trigger_screenshot(OverlayWin *ow, InputDev *devs, int dev_count,
                               const Config *cfg, CornerToast *ct) {
    if (ow->visible) {
        hide_overlay(ow, devs, dev_count);
        usleep(120000);
    }
    if (ct->visible) {
        hide_corner_toast(ow, ct);
        usleep(40000);
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        show_corner_toast(ow, ct, TOAST_WARN, "Erro na Screenshot",
                          "Falha interna ao iniciar captura.", "", 4000);
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execlp("python3", "python3",
               cfg->screenshot_helper,
               "--game-name", cfg->game_name[0] ? cfg->game_name : "Decky Lite",
               "--steam-gameid", cfg->steam_gameid[0] ? cfg->steam_gameid : "0",
               "--ui-display", cfg->ui_display[0] ? cfg->ui_display : ":0",
               "--game-display", cfg->game_display[0] ? cfg->game_display : ":1",
               (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    /* Pisca a tela imediatamente para dar feedback visual de captura */
    do_screen_flash(ow);

    char buf[1024] = {0};
    ssize_t total = 0;
    ssize_t n;
    while (total < (ssize_t)sizeof(buf) - 1 &&
           (n = read(pipefd[0], buf + total, sizeof(buf) - 1 - (size_t)total)) > 0) {
        total += n;
    }
    close(pipefd[0]);

    int status = 0;
    if (pid > 0) waitpid(pid, &status, 0);

    bool ok = extract_json_bool(buf, "ok");
    if (ok) {
        char folder[128] = {0};
        extract_json_str(buf, "folder", folder, sizeof(folder));
        bool steam_added = extract_json_bool(buf, "steam_added");
        char l1[160];
        snprintf(l1, sizeof(l1), "Salva em %s", folder[0] ? folder : "Imagens/");
        show_corner_toast(ow, ct, TOAST_SUCCESS,
                          "Screenshot salva!",
                          l1,
                          steam_added ? "Adicionada à galeria da Steam" : "Disponível na pasta Imagens",
                          4500);
    } else {
        show_corner_toast(ow, ct, TOAST_WARN,
                          "Falha na Screenshot",
                          "Não foi possível capturar a tela agora.",
                          "",
                          4000);
    }
}

/* ---------- Main ---------- */

int main(int argc, char **argv) {
    Config cfg;
    memset(&cfg, 0, sizeof(cfg));
    const char *env_mango = getenv("MANGOHUD_CONFIGFILE");
    if (env_mango) snprintf(cfg.mango_file, sizeof(cfg.mango_file), "%.511s", env_mango);
    const char *env_disp = getenv("DISPLAY");
    snprintf(cfg.ui_display, sizeof(cfg.ui_display), "%.31s", (env_disp && env_disp[0]) ? env_disp : ":0");
    const char *home = getenv("HOME");
    snprintf(cfg.screenshot_helper, sizeof(cfg.screenshot_helper), "%s/.local/bin/steam-lite-screenshot.py",
             home ? home : "/home/deck");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("steam-lite-overlay %s\n", STEAM_LITE_VERSION);
            return 0;
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--game-pid") == 0 && i + 1 < argc) {
            cfg.game_pid = (pid_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--game-pgid") == 0 && i + 1 < argc) {
            cfg.game_pgid = (pid_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--supervisor-pid") == 0 && i + 1 < argc) {
            cfg.supervisor_pid = (pid_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--focus-appid") == 0 && i + 1 < argc) {
            cfg.focus_appid = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--steam-gameid") == 0 && i + 1 < argc) {
            snprintf(cfg.steam_gameid, sizeof(cfg.steam_gameid), "%.63s", argv[++i]);
        } else if (strcmp(argv[i], "--game-name") == 0 && i + 1 < argc) {
            snprintf(cfg.game_name, sizeof(cfg.game_name), "%.159s", argv[++i]);
        } else if (strcmp(argv[i], "--mango-file") == 0 && i + 1 < argc) {
            snprintf(cfg.mango_file, sizeof(cfg.mango_file), "%.511s", argv[++i]);
        } else if (strcmp(argv[i], "--game-display") == 0 && i + 1 < argc) {
            snprintf(cfg.game_display, sizeof(cfg.game_display), "%.31s", argv[++i]);
        } else if (strcmp(argv[i], "--cgroup-procs") == 0 && i + 1 < argc) {
            snprintf(cfg.cgroup_procs, sizeof(cfg.cgroup_procs), "%.511s", argv[++i]);
        } else if (strcmp(argv[i], "--screenshot-helper") == 0 && i + 1 < argc) {
            snprintf(cfg.screenshot_helper, sizeof(cfg.screenshot_helper), "%.511s", argv[++i]);
        } else if (strcmp(argv[i], "--restart-flag") == 0 && i + 1 < argc) {
            snprintf(cfg.restart_flag, sizeof(cfg.restart_flag), "%.511s", argv[++i]);
        } else if (strcmp(argv[i], "--hybrid") == 0) {
            cfg.hybrid_mode = true;
        }
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    XSetErrorHandler(ignore_x11_error);

    OverlayWin ow;
    if (!init_overlay_window(&ow)) {
        return 1;
    }

    Display *game_dpy = NULL;
    Atom atom_steam_game = None;
    if (cfg.game_display[0]) {
        if (strcmp(cfg.game_display, cfg.ui_display) == 0) {
            game_dpy = ow.dpy;
        } else {
            game_dpy = XOpenDisplay(cfg.game_display);
        }
        if (game_dpy) {
            atom_steam_game = XInternAtom(game_dpy, "STEAM_GAME", False);
        }
    }

    InputDev devs[MAX_EVDEV_DEVICES];
    int dev_count = 0;
    scan_input_devices(devs, &dev_count, false);

    AudioState audio;
    memset(&audio, 0, sizeof(audio));
    CornerToast corner_toast;
    memset(&corner_toast, 0, sizeof(corner_toast));

    int selected = 0;
    bool mango_on = is_mangohud_enabled(cfg.mango_file);
    char toast[128] = {0};
    uint64_t toast_until = 0;
    uint64_t last_toggle_ms = 0;
    uint64_t last_shot_ms = 0;
    uint64_t last_nav_ms = 0;
    uint64_t last_scan_ms = now_ms();
    uint64_t last_ram_ms = 0;
    uint64_t last_focus_ms = 0;
    uint64_t last_lowram_check_ms = 0;
    uint64_t last_lowram_alert_ms = 0;

    while (g_running && game_session_alive(&cfg)) {
        uint64_t t = now_ms();

        /* Reescaneia controles/teclados a cada 2s */
        if (t - last_scan_ms >= 2000) {
            scan_input_devices(devs, &dev_count, ow.visible);
            last_scan_ms = t;
        }

        /* Reforça foco do Gamescope na janela do jogo (apenas no Modo Completo, sem a Steam) */
        if (!cfg.hybrid_mode && !ow.visible && t - last_focus_ms >= 1200) {
            sync_gamescope_focus(&ow, game_dpy, atom_steam_game, &cfg);
            last_focus_ms = t;
        }

        /* Expiração da notificação flutuante no canto */
        if (corner_toast.visible && t >= corner_toast.until_ms) {
            hide_corner_toast(&ow, &corner_toast);
        }

        /* Monitoramento automático de RAM baixa (< 300 MB livres -> alerta zswap) */
        if (t - last_lowram_check_ms >= 3000) {
            last_lowram_check_ms = t;
            double avail_mb = read_avail_ram_mb();
            if (avail_mb >= 0.0 && avail_mb < LOW_RAM_THRESHOLD_MB) {
                if (last_lowram_alert_ms == 0 || (t - last_lowram_alert_ms) >= LOW_RAM_COOLDOWN_MS) {
                    last_lowram_alert_ms = t;
                    char title[128];
                    snprintf(title, sizeof(title), "RAM baixa (%.0f MB livres)", avail_mb);
                    show_corner_toast(&ow, &corner_toast, TOAST_WARN,
                                      title,
                                      "Acima de 16 GB o sistema poderá",
                                      "usar o zswap/swap.",
                                      6000);
                }
            }
        }

        /* Limpa toast interno do menu */
        if (toast[0] && t >= toast_until) {
            toast[0] = '\0';
            if (ow.visible) {
                render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
            }
        }

        /* Atualiza RAM e processos a cada 1s enquanto o menu estiver aberto */
        if (ow.visible && t - last_ram_ms >= 1000) {
            render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
            last_ram_ms = t;
        }

        /* Drena eventos X11 */
        while (XPending(ow.dpy) > 0) {
            XEvent xev;
            XNextEvent(ow.dpy, &xev);
            if (xev.type == Expose) {
                if (xev.xexpose.window == ow.win && ow.visible) {
                    render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
                } else if (xev.xexpose.window == ow.toast_win && corner_toast.visible) {
                    render_corner_toast(&ow, &corner_toast);
                }
            }
        }

        /* Poll nos dispositivos evdev */
        struct pollfd pfds[MAX_EVDEV_DEVICES];
        for (int i = 0; i < dev_count; i++) {
            pfds[i].fd = devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }

        int ret = poll(pfds, (nfds_t)dev_count, 50);
        if (ret <= 0) continue;

        bool need_redraw = false;
        bool any_dead = false;

        for (int i = 0; i < dev_count; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                devs[i].dead = true;
                any_dead = true;
                continue;
            }
            if (!(pfds[i].revents & POLLIN)) continue;

            struct input_event ev;
            int rc;
            while ((rc = libevdev_next_event(devs[i].dev, LIBEVDEV_READ_FLAG_NORMAL, &ev)) == LIBEVDEV_READ_STATUS_SUCCESS ||
                   rc == LIBEVDEV_READ_STATUS_SYNC) {
                t = now_ms();

                /* Rastreia Start + L3 / Start + R3 para atalho no controle no Modo Híbrido
                 * (sem usar BTN_MODE/Home para nunca conflitar ou prender o chord layer da Steam) */
                if (ev.type == EV_KEY) {
                    if (ev.code == BTN_START) devs[i].start_held = (ev.value != 0);
                    else if (ev.code == BTN_THUMBL) devs[i].l3_held = (ev.value != 0);
                    else if (ev.code == BTN_THUMBR) devs[i].r3_held = (ev.value != 0);
                }

                /* Atalho global de Screenshot: tecla PrintScreen (KEY_SYSRQ) */
                if (ev.type == EV_KEY && ev.value == 1 && ev.code == KEY_SYSRQ) {
                    if (t - last_shot_ms >= 800) {
                        last_shot_ms = t;
                        trigger_screenshot(&ow, devs, dev_count, &cfg, &corner_toast);
                    }
                    continue;
                }

                /* Atalho global do Menu:
                 * - Modo Completo: Home/Guide/PS (BTN_MODE) ou F12
                 * - Modo Híbrido: Start + L3, Start + R3, ou F12 no teclado (Home fica 100% livre p/ Steam) */
                bool hybrid_pad_combo = cfg.hybrid_mode && ev.type == EV_KEY && ev.value == 1 &&
                                        ((ev.code == BTN_THUMBL && devs[i].start_held) ||
                                         (ev.code == BTN_START && devs[i].l3_held) ||
                                         (ev.code == BTN_THUMBR && devs[i].start_held) ||
                                         (ev.code == BTN_START && devs[i].r3_held));
                bool is_menu_key = (ev.type == EV_KEY && ev.value == 1 &&
                                    (ev.code == KEY_F12 || (!cfg.hybrid_mode && ev.code == BTN_MODE))) ||
                                   hybrid_pad_combo;
                if (is_menu_key) {
                    if (t - last_toggle_ms >= DEBOUNCE_MS) {
                        last_toggle_ms = t;
                        if (ow.visible) {
                            hide_overlay(&ow, devs, dev_count);
                        } else {
                            mango_on = is_mangohud_enabled(cfg.mango_file);
                            audio_refresh(&audio);
                            show_overlay(&ow, devs, dev_count);
                            render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
                            need_redraw = false;
                            last_ram_ms = t;
                        }
                    }
                    continue;
                }

                if (!ow.visible) continue;

                int move = 0;
                int horiz = 0;
                bool confirm = false;
                bool cancel = false;

                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == KEY_UP || ev.code == BTN_DPAD_UP) move = -1;
                    else if (ev.code == KEY_DOWN || ev.code == BTN_DPAD_DOWN) move = 1;
                    else if (ev.code == KEY_LEFT || ev.code == BTN_DPAD_LEFT) horiz = -1;
                    else if (ev.code == KEY_RIGHT || ev.code == BTN_DPAD_RIGHT) horiz = 1;
                    else if (ev.code == KEY_ENTER || ev.code == KEY_KPENTER ||
                             ev.code == KEY_SPACE || ev.code == BTN_SOUTH) confirm = true;
                    else if (ev.code == KEY_ESC || ev.code == BTN_EAST) cancel = true;
                } else if (ev.type == EV_ABS) {
                    if (ev.code == ABS_HAT0Y) {
                        if (ev.value < 0) move = -1;
                        else if (ev.value > 0) move = 1;
                    } else if (ev.code == ABS_HAT0X) {
                        if (ev.value < 0) horiz = -1;
                        else if (ev.value > 0) horiz = 1;
                    } else if (ev.code == ABS_Y) {
                        const struct input_absinfo *ai = libevdev_get_abs_info(devs[i].dev, ABS_Y);
                        if (ai && ai->maximum > ai->minimum) {
                            int mid = (ai->maximum + ai->minimum) / 2;
                            int span = (ai->maximum - ai->minimum) / 2;
                            int dir = 0;
                            if (ev.value < mid - span * 0.55) dir = -1;
                            else if (ev.value > mid + span * 0.55) dir = 1;
                            if (dir != devs[i].stick_y_dir) {
                                devs[i].stick_y_dir = dir;
                                if (dir != 0) move = dir;
                            }
                        }
                    } else if (ev.code == ABS_X) {
                        const struct input_absinfo *ai = libevdev_get_abs_info(devs[i].dev, ABS_X);
                        if (ai && ai->maximum > ai->minimum) {
                            int mid = (ai->maximum + ai->minimum) / 2;
                            int span = (ai->maximum - ai->minimum) / 2;
                            int dir = 0;
                            if (ev.value < mid - span * 0.55) dir = -1;
                            else if (ev.value > mid + span * 0.55) dir = 1;
                            if (dir != devs[i].stick_x_dir) {
                                devs[i].stick_x_dir = dir;
                                if (dir != 0) horiz = dir;
                            }
                        }
                    }
                }

                if (move != 0 && t - last_nav_ms >= 140) {
                    last_nav_ms = t;
                    selected = (selected + move + MENU_ITEMS) % MENU_ITEMS;
                    need_redraw = true;
                } else if (horiz != 0 && t - last_nav_ms >= 130) {
                    last_nav_ms = t;
                    if (selected == 1) {
                        audio_adjust_volume(&audio, horiz * 5);
                        need_redraw = true;
                    } else if (selected == 2) {
                        audio_cycle_sink(&audio, horiz);
                        if (audio.sink_count > 0) {
                            snprintf(toast, sizeof(toast), "Saída: %.60s", audio.sinks[audio.current_idx].desc);
                            toast_until = t + 2200;
                        }
                        need_redraw = true;
                    }
                } else if (cancel) {
                    hide_overlay(&ow, devs, dev_count);
                } else if (confirm && t - last_nav_ms >= 180) {
                    last_nav_ms = t;
                    if (selected == 0) {
                        hide_overlay(&ow, devs, dev_count);
                    } else if (selected == 1) {
                        audio_toggle_mute(&audio);
                        snprintf(toast, sizeof(toast), "%s", audio.muted ? "Áudio silenciado" : "Áudio ativado");
                        toast_until = t + 2000;
                        need_redraw = true;
                    } else if (selected == 2) {
                        audio_cycle_sink(&audio, 1);
                        if (audio.sink_count > 0) {
                            snprintf(toast, sizeof(toast), "Saída: %.60s", audio.sinks[audio.current_idx].desc);
                            toast_until = t + 2200;
                        }
                        need_redraw = true;
                    } else if (selected == 3) {
                        if (!cfg.mango_file[0]) {
                            snprintf(toast, sizeof(toast), "MangoHud desativado nas opções do plugin");
                        } else {
                            mango_on = toggle_mangohud(cfg.mango_file);
                            snprintf(toast, sizeof(toast), "MangoHud %s", mango_on ? "ativado!" : "desativado!");
                        }
                        toast_until = t + 2500;
                        need_redraw = true;
                    } else if (selected == 4) {
                        last_shot_ms = t;
                        trigger_screenshot(&ow, devs, dev_count, &cfg, &corner_toast);
                        need_redraw = false;
                    } else if (selected == 5) {
                        if (cfg.restart_flag[0]) {
                            FILE *rf = fopen(cfg.restart_flag, "w");
                            if (rf) {
                                fprintf(rf, "1\n");
                                fclose(rf);
                            }
                        }
                        snprintf(toast, sizeof(toast),
                                 cfg.hybrid_mode ? "Encerrando jogo e reiniciando a Steam..."
                                                 : "Encerrando jogo e voltando para a Steam...");
                        render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
                        terminate_game(&cfg);
                        g_running = 0;
                        break;
                    }
                }
            }
            if (rc < 0 && rc != -EAGAIN) {
                devs[i].dead = true;
                any_dead = true;
            }
        }

        if (any_dead) {
            compact_dead_devices(devs, &dev_count);
        }

        if (need_redraw && ow.visible && g_running) {
            render_overlay(&ow, &cfg, &audio, selected, mango_on, toast);
        }
    }

    close_all_devices(devs, &dev_count);
    if (game_dpy && game_dpy != ow.dpy) {
        XCloseDisplay(game_dpy);
    }
    destroy_overlay(&ow);
    return 0;
}
