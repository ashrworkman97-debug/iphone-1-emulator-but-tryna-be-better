#include "board.h"
#include "snapshot.h"
#include "storage.h"
#include "iphone1_camera.h"

#include <SDL.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PHONE_WIDTH 320u
#define PHONE_HEIGHT 480u
#define RGB_BYTES (PHONE_WIDTH * PHONE_HEIGHT * 3u)
#define CAMERA_WIDTH 320u
#define CAMERA_HEIGHT 240u
#define CAMERA_BYTES (CAMERA_WIDTH * CAMERA_HEIGHT * 4u)
#define RUN_SLICE 100000u
#define TOUCH_HOLD_TICKS 120000u
#define BUTTON_HOLD_TICKS 600000u
#define TOUCH_QUEUE_CAPACITY 64u
#define UI_WIDTH 1280
#define UI_HEIGHT 760

typedef struct {
    s5l_mt_contact_t contacts[MTZ2_CONTACT_MAX];
    unsigned count;
    bool motion;
} touch_state_t;

typedef struct {
    s5l8900_t machine;
    bool machine_ready;
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *screen;
    SDL_Texture *camera_preview;
    SDL_AudioDeviceID audio;
    char resources[PATH_MAX];
    char profile_dir[PATH_MAX];
    char packages_dir[PATH_MAX];
    char home_snapshot[PATH_MAX];
    char current_generation[128];
    uint8_t *rgb;
    uint8_t *camera_rgba;
    bool running;
    bool paused;
    bool mouse_down;
    bool mouse_button_active;
    unsigned mouse_button_which;
    touch_state_t touch_queue[TOUCH_QUEUE_CAPACITY];
    unsigned touch_queue_head;
    unsigned touch_queue_count;
    touch_state_t requested_touch;
    touch_state_t applied_touch;
    uint64_t contact_down_ticks[MTZ2_CONTACT_MAX + 1u];
    bool button_down[S5L_BUTTON_COUNT];
    bool button_release_pending[S5L_BUTTON_COUNT];
    bool button_force_release[S5L_BUTTON_COUNT];
    uint64_t button_down_ticks[S5L_BUTTON_COUNT];
    bool ringer_state;
    bool storage_full_mode;
    int camera_state;
    char camera_message[192];
    char storage_message[192];
    uint64_t last_stats_counter;
    uint64_t last_stats_cycles;
    double instructions_per_second;
    char status[256];
} app_t;

static const char *arm_status_name(arm_status_t status) {
    switch (status) {
        case ARM_OK: return "ARM_OK";
        case ARM_UNDEFINED: return "ARM_UNDEFINED";
        case ARM_HALT: return "ARM_HALT";
        case ARM_GUEST_UNDEFINED: return "ARM_GUEST_UNDEFINED";
        default: return "unknown CPU status";
    }
}

static bool path_join(char *out, size_t cap, const char *left, const char *right) {
    int n;
    if (!left || !right || !out || !cap) return false;
    n = snprintf(out, cap, "%s%s%s", left,
                 left[0] && left[strlen(left) - 1u] == '/' ? "" : "/",
                 right);
    return n > 0 && (size_t)n < cap;
}

static bool file_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool read_pointer(const char *directory, const char *name,
                         char *generation, size_t cap) {
    char path[PATH_MAX];
    FILE *file;
    size_t n;
    if (!path_join(path, sizeof path, directory, name)) return false;
    file = fopen(path, "rb");
    if (!file) return false;
    n = fread(generation, 1u, cap - 1u, file);
    fclose(file);
    generation[n] = '\0';
    while (n && (generation[n - 1u] == '\n' ||
                 generation[n - 1u] == '\r' ||
                 generation[n - 1u] == ' ' ||
                 generation[n - 1u] == '\t')) generation[--n] = '\0';
    if (!n || n >= cap - 1u) return false;
    for (size_t i = 0; i < n; i++)
        if (!((generation[i] >= 'a' && generation[i] <= 'z') ||
              (generation[i] >= 'A' && generation[i] <= 'Z') ||
              (generation[i] >= '0' && generation[i] <= '9') ||
              generation[i] == '-')) return false;
    return true;
}

static bool write_pointer_atomic(const char *directory, const char *name,
                                 const char *generation) {
    char path[PATH_MAX], temporary[PATH_MAX];
    FILE *file;
    int n;
    if (!path_join(path, sizeof path, directory, name)) return false;
    n = snprintf(temporary, sizeof temporary, "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof temporary) return false;
    file = fopen(temporary, "wb");
    if (!file) return false;
    bool ok = fprintf(file, "%s\n", generation) > 0 &&
              fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0) ok = false;
    if (!ok || rename(temporary, path) != 0) {
        (void)remove(temporary);
        return false;
    }
    return true;
}

static bool load_generation(app_t *app, const char *generation) {
    char folder[PATH_MAX], snapshot[PATH_MAX], nand[PATH_MAX];
    snapshot_status_t ss;
    storage_status_t ns;
    if (!generation || !*generation) return false;
    for (const char *p = generation; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-')) return false;
    if (!path_join(folder, sizeof folder, app->profile_dir, generation) ||
        !path_join(snapshot, sizeof snapshot, folder, "phone.snap") ||
        !path_join(nand, sizeof nand, folder, "phone.nand") ||
        !file_exists(snapshot) || !file_exists(nand)) return false;
    ns = storage_load_sparse_nand(app->machine.nand, nand);
    if (ns != STORAGE_OK) {
        snprintf(app->status, sizeof app->status, "Saved NAND restore failed: %s",
                 storage_strerror(ns));
        return false;
    }
    ss = snapshot_load(&app->machine, snapshot);
    if (ss != SNAP_OK) {
        snprintf(app->status, sizeof app->status, "Saved phone restore failed: %s",
                 snapshot_strerror(ss));
        return false;
    }
    if (!s5l8900_set_cycles_per_insn(&app->machine, 1u)) {
        snprintf(app->status, sizeof app->status, "Could not restore the iPhone CPU clock.");
        return false;
    }
    snprintf(app->current_generation, sizeof app->current_generation, "%s", generation);
    return true;
}

static bool reset_machine(app_t *app) {
    const s5l_board_t *board = s5l_board_find("m68");
    if (app->machine_ready) {
        s5l8900_free(&app->machine);
        app->machine_ready = false;
    }
    memset(&app->machine, 0, sizeof app->machine);
    if (!board || !s5l_board_init(board, &app->machine, 256u * 1024u * 1024u)) {
        snprintf(app->status, sizeof app->status, "Could not initialize the M68 iPhone hardware model.");
        return false;
    }
    app->machine_ready = true;
    if (!s5l8900_set_cycles_per_insn(&app->machine, 1u)) {
        snprintf(app->status, sizeof app->status, "Could not configure the iPhone CPU clock.");
        return false;
    }
    return true;
}

static void release_restored_inputs(app_t *app) {
    memset(&app->requested_touch, 0, sizeof app->requested_touch);
    memset(&app->applied_touch, 0, sizeof app->applied_touch);
    app->touch_queue_head = 0u;
    app->touch_queue_count = 0u;
    memset(app->contact_down_ticks, 0, sizeof app->contact_down_ticks);
    (void)s5l8900_set_touch(&app->machine, NULL, 0u);
    for (unsigned which = 0; which < S5L_BUTTON_COUNT; which++) {
        if (which == S5L_BUTTON_RINGERAB) continue;
        if (s5l_buttons_held(&app->machine.buttons, which)) {
            app->button_down[which] = true;
            app->button_release_pending[which] = true;
            app->button_force_release[which] = true;
            app->button_down_ticks[which] =
                app->machine.timer.ticks > BUTTON_HOLD_TICKS
                    ? app->machine.timer.ticks - BUTTON_HOLD_TICKS : 0u;
        }
    }
    app->ringer_state = s5l_buttons_held(&app->machine.buttons, S5L_BUTTON_RINGERAB);
}
static bool load_default_snapshot(app_t *app) {
    snapshot_status_t ss;
    if (!file_exists(app->home_snapshot)) {
        snprintf(app->status, sizeof app->status,
                 "The app bundle is missing Resources/home_1A543a.snap.");
        return false;
    }
    ss = snapshot_load(&app->machine, app->home_snapshot);
    if (ss != SNAP_OK) {
        snprintf(app->status, sizeof app->status, "Bundled iPhone OS checkpoint failed: %s",
                 snapshot_strerror(ss));
        return false;
    }
    if (!s5l8900_set_cycles_per_insn(&app->machine, 1u)) {
        snprintf(app->status, sizeof app->status, "Could not restore the iPhone CPU clock.");
        return false;
    }
    app->current_generation[0] = '\0';
    return true;
}

static bool initialize_guest(app_t *app) {
    char generation[128];
    if (!reset_machine(app)) return false;
    if (read_pointer(app->profile_dir, "current", generation, sizeof generation) &&
        load_generation(app, generation)) {
        snprintf(app->status, sizeof app->status, "Restored your saved iPhone.");
        release_restored_inputs(app);
        return true;
    }
    /* A failed current generation may already have replaced the NAND image.
     * Reinitialize the full machine before trying the previous paired save. */
    if (!reset_machine(app)) return false;
    if (read_pointer(app->profile_dir, "previous", generation, sizeof generation) &&
        load_generation(app, generation)) {
        (void)write_pointer_atomic(app->profile_dir, "current", generation);
        snprintf(app->status, sizeof app->status, "Restored the previous good iPhone save.");
        release_restored_inputs(app);
        return true;
    }
    if (!reset_machine(app) || !load_default_snapshot(app)) return false;
    snprintf(app->status, sizeof app->status, "Loaded the original iPhone OS 1.0 checkpoint.");
    release_restored_inputs(app);
    return true;
}

static bool save_checkpoint(app_t *app) {
    char generation[128], folder[PATH_MAX], snapshot[PATH_MAX], nand[PATH_MAX];
    char old_generation[128];
    static unsigned sequence;
    int n;
    if (!app->machine_ready) return false;
    n = snprintf(generation, sizeof generation, "checkpoint-%lld-%ld-%u",
                 (long long)time(NULL), (long)getpid(), ++sequence);
    if (n < 0 || (size_t)n >= sizeof generation ||
        !path_join(folder, sizeof folder, app->profile_dir, generation) ||
        mkdir(folder, 0700) != 0 ||
        !path_join(snapshot, sizeof snapshot, folder, "phone.snap") ||
        !path_join(nand, sizeof nand, folder, "phone.nand")) {
        snprintf(app->status, sizeof app->status, "Could not create a save folder: %s",
                 strerror(errno));
        return false;
    }
    storage_status_t ns = storage_save_sparse_nand(app->machine.nand, nand);
    if (ns != STORAGE_OK) {
        snprintf(app->status, sizeof app->status, "NAND save failed: %s",
                 storage_strerror(ns));
        (void)remove(nand);
        (void)rmdir(folder);
        return false;
    }
    snapshot_status_t ss = snapshot_save(&app->machine, snapshot);
    if (ss != SNAP_OK) {
        snprintf(app->status, sizeof app->status, "Phone save failed: %s",
                 snapshot_strerror(ss));
        (void)remove(snapshot);
        (void)remove(nand);
        (void)rmdir(folder);
        return false;
    }
    if (read_pointer(app->profile_dir, "current", old_generation, sizeof old_generation))
        (void)write_pointer_atomic(app->profile_dir, "previous", old_generation);
    if (!write_pointer_atomic(app->profile_dir, "current", generation)) {
        snprintf(app->status, sizeof app->status, "The checkpoint was saved, but its index could not be updated.");
        return false;
    }
    snprintf(app->current_generation, sizeof app->current_generation, "%s", generation);
    snprintf(app->status, sizeof app->status, "Saved iPhone OS 1.0.");
    return true;
}

static bool reload_checkpoint(app_t *app) {
    char generation[128];
    if (!read_pointer(app->profile_dir, "current", generation, sizeof generation)) {
        snprintf(app->status, sizeof app->status, "There is no saved checkpoint yet. Press F5 to save one.");
        return false;
    }
    if (!load_generation(app, generation)) return false;
    release_restored_inputs(app);
    app->mouse_down = false;
    app->touch_release_pending = false;
    snprintf(app->status, sizeof app->status, "Reloaded your saved iPhone.");
    return true;
}

static bool scanout(app_t *app) {
    unsigned window;
    uint32_t width = 0u, height = 0u;
    if (!app->machine_ready || !app->rgb) return false;
    window = s5l_clcd_active_window(&app->machine.clcd);
    if (window == CLCD_WIN_NONE) return false;
    if (!s5l_clcd_scanout(&app->machine.clcd, window, app->machine.ram,
                          app->machine.ram_base, app->machine.ram_size,
                          app->rgb, RGB_BYTES, &width, &height)) return false;
    return width == PHONE_WIDTH && height == PHONE_HEIGHT;
}

static bool write_ppm(const char *path, const uint8_t *rgb) {
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    bool ok = fprintf(file, "P6\n%u %u\n255\n", PHONE_WIDTH, PHONE_HEIGHT) > 0 &&
              fwrite(rgb, 1u, RGB_BYTES, file) == RGB_BYTES;
    if (fclose(file) != 0) ok = false;
    return ok;
}

static void update_input_releases(app_t *app);
static bool press_button(app_t *app, unsigned which);

static bool wait_for_button_ready(app_t *app, unsigned which) {
    unsigned line = s5l_button_line(which);
    unsigned group = line >> 5u;
    uint32_t mask = 1u << (line & 31u);
    for (unsigned attempt = 0u; attempt < 100u; attempt++) {
        update_input_releases(app);
        if ((app->machine.gpioic.en[group] & mask) &&
            !s5l_gpioic_pending(&app->machine.gpioic, line)) return true;
        arm_status_t status = ARM_OK;
        (void)s5l8900_run(&app->machine, 500000u, &status);
        if (status != ARM_OK) return false;
    }
    return false;
}

static int self_test(const char *resources) {
    app_t app;
    char snapshot[PATH_MAX], nand[PATH_MAX], ppm[PATH_MAX];
    char temp[] = "/tmp/iphone1-native-test-XXXXXX";
    arm_status_t status = ARM_OK;
    unsigned steps;
    size_t colored = 0u;
    memset(&app, 0, sizeof app);
    if (snprintf(app.resources, sizeof app.resources, "%s", resources) >= (int)sizeof app.resources ||
        !path_join(app.home_snapshot, sizeof app.home_snapshot, resources, "home_1A543a.snap"))
        return 2;
    if (!mkdtemp(temp)) {
        fprintf(stderr, "FAIL could not create self-test directory: %s\n", strerror(errno));
        return 2;
    }
    if (!reset_machine(&app)) {
        fprintf(stderr, "FAIL %s\n", app.status);
        return 2;
    }
    if (!load_default_snapshot(&app)) {
        fprintf(stderr, "FAIL %s\n", app.status);
        s5l8900_free(&app.machine);
        return 2;
    }
    app.rgb = (uint8_t *)malloc(RGB_BYTES);
    if (!app.rgb) {
        fprintf(stderr, "FAIL could not allocate the native guest framebuffer\n");
        s5l8900_free(&app.machine);
        return 2;
    }
    release_restored_inputs(&app);
    if (!wait_for_button_ready(&app, S5L_BUTTON_MENU)) {
        fprintf(stderr, "FAIL Home-button interrupt did not become ready (enabled=0x%08x pending=%d held=%d)\n",
                app.machine.gpioic.en[1],
                s5l_gpioic_pending(&app.machine.gpioic, S5L_BUTTON_MENU),
                s5l_buttons_held(&app.machine.buttons, S5L_BUTTON_MENU));
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    printf("PASS native M68 hardware model initialized\n");
    printf("PASS bundled iPhone OS 1.0 machine checkpoint restored\n");
    if (!scanout(&app)) {
        fprintf(stderr, "FAIL the restored guest has no 320x480 CLCD framebuffer\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    for (size_t i = 0; i < RGB_BYTES; i += 3u)
        if (app.rgb[i] || app.rgb[i + 1u] || app.rgb[i + 2u]) colored++;
    if (colored < 100u) {
        fprintf(stderr, "FAIL the guest framebuffer is blank (%zu non-black pixels)\n", colored);
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    if (!path_join(ppm, sizeof ppm, temp, "guest-frame.ppm") || !write_ppm(ppm, app.rgb)) {
        fprintf(stderr, "FAIL could not write the guest framebuffer proof image\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    printf("PASS genuine guest framebuffer scanout is active (%zu non-black pixels)\n", colored);

    s5l_mt_contact_t contact = {1u, MTZ2_PHASE_TOUCHING, 160u, 315u, 255u, 8u, 8u};
    if (!s5l8900_set_touch(&app.machine, &contact, 1u)) {
        fprintf(stderr, "FAIL native touch-down was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    if (!s5l8900_set_touch(&app.machine, NULL, 0u)) {
        fprintf(stderr, "FAIL native touch-up was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    if (!press_button(&app, S5L_BUTTON_MENU)) {
        fprintf(stderr, "FAIL native Home-button press was rejected by the GPIO model (%s)\\n",
                app.status);
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    for (unsigned attempt = 0u; attempt < 256u &&
         app.button_release_pending[S5L_BUTTON_MENU]; attempt++) {
        arm_status_t button_status = ARM_OK;
        (void)s5l8900_run(&app.machine, 500000u, &button_status);
        if (button_status != ARM_OK) break;
        update_input_releases(&app);
    }
    if (app.button_release_pending[S5L_BUTTON_MENU] ||
        s5l_buttons_held(&app.machine.buttons, S5L_BUTTON_MENU)) {
        fprintf(stderr, "FAIL native Home-button press/release did not complete\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    printf("PASS native touchscreen and physical Home-button input accepted and released\n");

    if (!path_join(snapshot, sizeof snapshot, temp, "phone.snap") ||
        !path_join(nand, sizeof nand, temp, "phone.nand")) {
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    if (storage_save_sparse_nand(app.machine.nand, nand) != STORAGE_OK ||
        snapshot_save(&app.machine, snapshot) != SNAP_OK ||
        storage_load_sparse_nand(app.machine.nand, nand) != STORAGE_OK ||
        snapshot_load(&app.machine, snapshot) != SNAP_OK) {
        fprintf(stderr, "FAIL paired NAND/snapshot persistence test\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    steps = s5l8900_run(&app.machine, 100000u, &status);
    if (!steps || status != ARM_OK || !scanout(&app)) {
        fprintf(stderr, "FAIL guest did not resume after snapshot restore (status=%s)\n",
                arm_status_name(status));
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    printf("PASS paired NAND and full-machine snapshot save/restore\n");
    printf("PASS restored guest resumed execution (%llu retired instructions)\n",
           (unsigned long long)app.machine.cpu.cycles);
    s5l8900_free(&app.machine);
    free(app.rgb);
    (void)remove(snapshot);
    (void)remove(nand);
    (void)remove(ppm);
    (void)rmdir(temp);
    return 0;
}

static unsigned touch_contact_mask(const touch_state_t *state) {
    unsigned mask = 0u;
    for (unsigned i = 0; i < state->count; i++)
        mask |= 1u << state->contacts[i].id;
    return mask;
}

static bool release_button_now(app_t *app, unsigned which) {
    if (s5l8900_set_button(&app->machine, which, false)) {
        app->button_down[which] = false;
        app->button_release_pending[which] = false;
        app->button_force_release[which] = false;
        return true;
    }
    app->button_release_pending[which] = true;
    return false;
}

static void update_input_releases(app_t *app) {
    while (app->touch_queue_count) {
        const touch_state_t *next = &app->touch_queue[app->touch_queue_head];
        unsigned old_mask = touch_contact_mask(&app->applied_touch);
        unsigned new_mask = touch_contact_mask(next);
        for (unsigned id = 1u; id <= MTZ2_CONTACT_MAX; id++) {
            if ((old_mask & ~new_mask & (1u << id)) &&
                app->machine.timer.ticks - app->contact_down_ticks[id] <
                    TOUCH_HOLD_TICKS) goto buttons;
            if (app->machine.mtz1.firmware &&
                (old_mask & ~new_mask & (1u << id))) {
                for (unsigned i = 0u; i < app->machine.mtz1.last_n; i++)
                    if (app->machine.mtz1.last_contacts[i].id == id &&
                        app->machine.mtz1.last_contacts[i].phase == MTZ2_PHASE_MAKE_TOUCH)
                        goto buttons;
            }
        }
        if (!s5l8900_set_touch(&app->machine, next->contacts, next->count))
            break;
        for (unsigned id = 1u; id <= MTZ2_CONTACT_MAX; id++)
            if (new_mask & ~old_mask & (1u << id))
                app->contact_down_ticks[id] = app->machine.timer.ticks;
        app->applied_touch = *next;
        app->touch_queue_head = (app->touch_queue_head + 1u) % TOUCH_QUEUE_CAPACITY;
        app->touch_queue_count--;
    }
buttons:
    for (unsigned which = 0u; which < S5L_BUTTON_COUNT; which++) {
        if (app->button_release_pending[which] &&
            (app->button_force_release[which] ||
             app->machine.timer.ticks - app->button_down_ticks[which] >=
                 BUTTON_HOLD_TICKS))
            (void)release_button_now(app, which);
    }
}

static bool enqueue_touch(app_t *app, const touch_state_t *next) {
    touch_state_t state = *next;
    state.motion = touch_contact_mask(next) == touch_contact_mask(&app->requested_touch);
    if (app->touch_queue_count && state.motion) {
        unsigned tail = (app->touch_queue_head + app->touch_queue_count - 1u) %
                        TOUCH_QUEUE_CAPACITY;
        if (app->touch_queue[tail].motion &&
            touch_contact_mask(&app->touch_queue[tail]) == touch_contact_mask(next)) {
            app->touch_queue[tail] = state;
            app->requested_touch = state;
            return true;
        }
    }
    if (app->touch_queue_count == TOUCH_QUEUE_CAPACITY) {
        snprintf(app->status, sizeof app->status,
                 "Touch queue full. Lift your finger and retry.");
        return false;
    }
    unsigned tail = (app->touch_queue_head + app->touch_queue_count) %
                    TOUCH_QUEUE_CAPACITY;
    app->touch_queue[tail] = state;
    app->touch_queue_count++;
    app->requested_touch = state;
    update_input_releases(app);
    return true;
}

static bool press_button(app_t *app, unsigned which) {
    if (which >= S5L_BUTTON_COUNT) return false;
    if (which == S5L_BUTTON_RINGERAB) {
        bool desired = !app->ringer_state;
        if (!s5l8900_set_button(&app->machine, which, desired)) {
            snprintf(app->status, sizeof app->status, "Ringer switch is busy.");
            return false;
        }
        app->ringer_state = desired;
        return true;
    }
    if (app->button_down[which]) return true;
    if (app->button_release_pending[which]) {
        (void)release_button_now(app, which);
        if (app->button_release_pending[which]) return false;
    }
    if (!s5l8900_set_button(&app->machine, which, true)) {
        snprintf(app->status, sizeof app->status,
                 "iPhone button %u is busy; try again.", which);
        return false;
    }
    app->button_down[which] = true;
    app->button_release_pending[which] = false;
    app->button_force_release[which] = false;
    app->button_down_ticks[which] = app->machine.timer.ticks;
    return true;
}

static void schedule_button_release(app_t *app, unsigned which, bool force) {
    if (which >= S5L_BUTTON_COUNT || which == S5L_BUTTON_RINGERAB) return;
    if (!app->button_down[which] &&
        !s5l_buttons_held(&app->machine.buttons, which)) return;
    app->button_release_pending[which] = true;
    app->button_force_release[which] = force;
    update_input_releases(app);
}

static void release_all_inputs(app_t *app) {
    touch_state_t empty = {0};
    app->mouse_down = false;
    (void)enqueue_touch(app, &empty);
    for (unsigned which = 0u; which < S5L_BUTTON_COUNT; which++) {
        if (which == S5L_BUTTON_RINGERAB) continue;
        if (app->button_down[which] ||
            s5l_buttons_held(&app->machine.buttons, which)) {
            app->button_down[which] = true;
            app->button_release_pending[which] = true;
            app->button_force_release[which] = true;
        }
    }
    update_input_releases(app);
}

static void button_tap(app_t *app, unsigned which) {
    if (press_button(app, which))
        schedule_button_release(app, which, false);
}

static void make_screenshot(app_t *app) {
    SDL_Surface *surface;
    char path[PATH_MAX];
    const char *home = getenv("HOME");
    time_t now = time(NULL);
    struct tm tm_now;
    char stamp[32];
    if (!scanout(app)) {
        snprintf(app->status, sizeof app->status, "The iPhone display is currently off.");
        return;
    }
    localtime_r(&now, &tm_now);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm_now);
    if (!home || snprintf(path, sizeof path, "%s/Desktop/iPhone-OS-1-%s.bmp", home, stamp) >= (int)sizeof path) {
        snprintf(app->status, sizeof app->status, "Could not determine a screenshot destination.");
        return;
    }
    surface = SDL_CreateRGBSurfaceWithFormatFrom(app->rgb, PHONE_WIDTH, PHONE_HEIGHT,
                                                  24, PHONE_WIDTH * 3u,
                                                  SDL_PIXELFORMAT_RGB24);
    if (!surface) {
        snprintf(app->status, sizeof app->status, "Screenshot surface failed: %s", SDL_GetError());
        return;
    }
    int result = SDL_SaveBMP(surface, path);
    SDL_FreeSurface(surface);
    snprintf(app->status, sizeof app->status, result == 0 ?
             "Screenshot saved to your Desktop." : "Screenshot failed: %s",
             result == 0 ? "" : SDL_GetError());
}

static void set_touch_from_window(app_t *app, int window_x, int window_y, bool down) {
    float logical_x = 0.0f, logical_y = 0.0f;
    SDL_RenderWindowToLogical(app->renderer, window_x, window_y, &logical_x, &logical_y);
    int x = (int)logical_x;
    int y = (int)logical_y;
    if (x < 0) x = 0;
    if (x >= (int)PHONE_WIDTH) x = (int)PHONE_WIDTH - 1;
    if (y < 0) y = 0;
    if (y >= (int)PHONE_HEIGHT) y = (int)PHONE_HEIGHT - 1;
    s5l_mt_contact_t contact = {1u, MTZ2_PHASE_TOUCHING,
                                (uint16_t)x, (uint16_t)y, 255u, 8u, 8u};
    if (down) {
        if (!app->mouse_down) app->touch_down_ticks = app->machine.timer.ticks;
        if (s5l8900_set_touch(&app->machine, &contact, 1u)) {
            app->mouse_down = true;
            app->touch_release_pending = false;
        }
    } else if (app->mouse_down) {
        app->touch_release_pending = true;
        release_touch(app);
    }
}

static void handle_key(app_t *app, SDL_Keycode key, bool pressed, bool repeat) {
    unsigned button;
    if (pressed && repeat) return;
    if (key == SDLK_q && pressed) { app->running = false; return; }
    if (key == SDLK_SPACE && pressed) {
        app->paused = !app->paused;
        if (app->audio) SDL_PauseAudioDevice(app->audio, app->paused ? 1 : 0);
        snprintf(app->status, sizeof app->status, "%s", app->paused ? "Paused." : "Resumed.");
        return;
    }
    if (key == SDLK_F5 && pressed) { (void)save_checkpoint(app); return; }
    if (key == SDLK_F9 && pressed) { (void)reload_checkpoint(app); return; }
    if (key == SDLK_F12 && pressed) { make_screenshot(app); return; }
    if (key == SDLK_r && pressed) {
        app->ringer_state = !app->ringer_state;
        if (!s5l8900_set_button(&app->machine, S5L_BUTTON_RINGERAB, app->ringer_state))
            snprintf(app->status, sizeof app->status, "Ringer switch is busy.");
        else snprintf(app->status, sizeof app->status, "Ringer switch %s.",
                      app->ringer_state ? "set to silent" : "set to ring");
        return;
    }
    if (key == SDLK_ESCAPE || key == SDLK_h) button = S5L_BUTTON_MENU;
    else if (key == SDLK_p) button = S5L_BUTTON_HOLD;
    else if (key == SDLK_UP) button = S5L_BUTTON_VOLUP;
    else if (key == SDLK_DOWN) button = S5L_BUTTON_VOLDOWN;
    else return;
    if (pressed) press_button(app, button);
    else {
        app->button_release_pending[button] = true;
        update_input_releases(app);
    }
}

static void process_events(app_t *app) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
            case SDL_QUIT:
                app->running = false;
                break;
            case SDL_KEYDOWN:
                handle_key(app, event.key.keysym.sym, true, event.key.repeat != 0);
                break;
            case SDL_KEYUP:
                handle_key(app, event.key.keysym.sym, false, false);
                break;
            case SDL_MOUSEBUTTONDOWN:
                if (event.button.button == SDL_BUTTON_LEFT)
                    set_touch_from_window(app, event.button.x, event.button.y, true);
                break;
            case SDL_MOUSEMOTION:
                if (app->mouse_down)
                    set_touch_from_window(app, event.motion.x, event.motion.y, true);
                break;
            case SDL_MOUSEBUTTONUP:
                if (event.button.button == SDL_BUTTON_LEFT)
                    set_touch_from_window(app, event.button.x, event.button.y, false);
                break;
            case SDL_WINDOWEVENT:
                if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                    release_all_inputs(app);
                if (event.window.event == SDL_WINDOWEVENT_CLOSE)
                    app->running = false;
                break;
            default:
                break;
        }
    }
}

static void drain_audio(app_t *app) {
    int16_t samples[1024u * 2u];
    if (!app->audio) return;
    if (SDL_GetQueuedAudioSize(app->audio) > 176400u) SDL_ClearQueuedAudio(app->audio);
    while (s5l8900_audio_available(&app->machine)) {
        size_t count = s5l8900_audio_read(&app->machine, samples, 1024u);
        if (!count) break;
        if (SDL_QueueAudio(app->audio, samples, (Uint32)(count * 2u * sizeof(int16_t))) != 0)
            break;
    }
}

static void render(app_t *app) {
    SDL_SetRenderDrawColor(app->renderer, 0u, 0u, 0u, 255u);
    SDL_RenderClear(app->renderer);
    if (scanout(app))
        (void)SDL_UpdateTexture(app->screen, NULL, app->rgb, PHONE_WIDTH * 3u);
    if (app->screen && scanout(app))
        (void)SDL_RenderCopy(app->renderer, app->screen, NULL, NULL);
    SDL_RenderPresent(app->renderer);
}

static void update_title(app_t *app) {
    uint64_t now = SDL_GetPerformanceCounter();
    uint64_t frequency = SDL_GetPerformanceFrequency();
    if (!app->last_stats_counter) {
        app->last_stats_counter = now;
        app->last_stats_cycles = app->machine.cpu.cycles;
        return;
    }
    uint64_t elapsed = now - app->last_stats_counter;
    if (elapsed >= frequency / 2u) {
        uint64_t cycles = app->machine.cpu.cycles;
        app->instructions_per_second =
            elapsed ? (double)(cycles - app->last_stats_cycles) *
                      (double)frequency / (double)elapsed : 0.0;
        app->last_stats_counter = now;
        app->last_stats_cycles = cycles;
        char title[256];
        double ratio = app->machine.cpu_hz ?
            app->instructions_per_second / (double)app->machine.cpu_hz : 0.0;
        snprintf(title, sizeof title,
                 "iPhone OS 1.0  |  %.1f M instr/s  |  %.2fx guest speed%s",
                 app->instructions_per_second / 1000000.0, ratio,
                 app->paused ? "  |  PAUSED" : "");
        SDL_SetWindowTitle(app->window, title);
    }
}

static void run_guest_budget(app_t *app) {
    const uint64_t frequency = SDL_GetPerformanceFrequency();
    const uint64_t budget = frequency * 12u / 1000u;
    const uint64_t start = SDL_GetPerformanceCounter();
    while (app->running && !app->paused &&
           SDL_GetPerformanceCounter() - start < budget) {
        process_events(app);
        if (!app->running || app->paused) break;
        update_input_releases(app);
        arm_status_t status = ARM_OK;
        unsigned ran = s5l8900_run(&app->machine, RUN_SLICE, &status);
        drain_audio(app);
        if (status != ARM_OK) {
            snprintf(app->status, sizeof app->status,
                     "Guest CPU stopped: %s (PC 0x%08x)",
                     arm_status_name(status), app->machine.cpu.r[15]);
            app->paused = true;
            if (app->audio) SDL_PauseAudioDevice(app->audio, 1);
            break;
        }
        if (!ran) break;
    }
}

static bool start_sdl(app_t *app) {
    SDL_AudioSpec wanted;
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        snprintf(app->status, sizeof app->status, "SDL initialization failed: %s", SDL_GetError());
        return false;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    app->window = SDL_CreateWindow("iPhone OS 1.0", SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, 640, 960,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!app->window) {
        snprintf(app->status, sizeof app->status, "Could not create the iPhone window: %s",
                 SDL_GetError());
        return false;
    }
    app->renderer = SDL_CreateRenderer(app->window, -1,
                                       SDL_RENDERER_ACCELERATED);
    if (!app->renderer)
        app->renderer = SDL_CreateRenderer(app->window, -1, SDL_RENDERER_SOFTWARE);
    if (!app->renderer) {
        snprintf(app->status, sizeof app->status, "Could not create the screen renderer: %s",
                 SDL_GetError());
        return false;
    }
    (void)SDL_RenderSetLogicalSize(app->renderer, PHONE_WIDTH, PHONE_HEIGHT);
    (void)SDL_RenderSetIntegerScale(app->renderer, SDL_TRUE);
    app->screen = SDL_CreateTexture(app->renderer, SDL_PIXELFORMAT_RGB24,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    PHONE_WIDTH, PHONE_HEIGHT);
    if (!app->screen) {
        snprintf(app->status, sizeof app->status, "Could not allocate the guest display texture: %s",
                 SDL_GetError());
        return false;
    }
    memset(&wanted, 0, sizeof wanted);
    wanted.freq = (int)s5l8900_audio_rate(&app->machine);
    wanted.format = AUDIO_S16LSB;
    wanted.channels = 2u;
    wanted.samples = 1024u;
    app->audio = SDL_OpenAudioDevice(NULL, 0, &wanted, NULL, 0);
    if (app->audio) SDL_PauseAudioDevice(app->audio, 0);
    else fprintf(stderr, "Audio output unavailable: %s\n", SDL_GetError());
    return true;
}

static char *default_resources_path(void) {
    char *base = SDL_GetBasePath();
    char *result;
    if (!base) return NULL;
    result = (char *)SDL_malloc(PATH_MAX);
    if (result) {
        int n = snprintf(result, PATH_MAX, "%s../Resources", base);
        if (n < 0 || n >= PATH_MAX) {
            SDL_free(result);
            result = NULL;
        }
    }
    SDL_free(base);
    return result;
}

static bool configure_paths(app_t *app, const char *resources) {
    char *default_path = NULL;
    if (resources) {
        if (snprintf(app->resources, sizeof app->resources, "%s", resources) >=
            (int)sizeof app->resources) return false;
    } else {
        default_path = default_resources_path();
        if (!default_path) return false;
        snprintf(app->resources, sizeof app->resources, "%s", default_path);
        SDL_free(default_path);
    }
    if (!path_join(app->home_snapshot, sizeof app->home_snapshot,
                   app->resources, "home_1A543a.snap")) return false;
    char *pref = SDL_GetPrefPath("2007.mobile", "iPhone OS 1.0");
    if (!pref) return false;
    int n = snprintf(app->profile_dir, sizeof app->profile_dir, "%s", pref);
    SDL_free(pref);
    if (n < 0 || n >= (int)sizeof app->profile_dir) return false;
    return true;
}

int main(int argc, char **argv) {
    app_t app;
    const char *resources = NULL;
    bool testing = false;
    memset(&app, 0, sizeof app);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--resources") && i + 1 < argc) resources = argv[++i];
        else if (!strcmp(argv[i], "--self-test")) testing = true;
        else {
            fprintf(stderr, "Usage: IPhoneOS1 [--resources DIR] [--self-test]\n");
            return 2;
        }
    }
    if (testing) {
        if (!resources) {
            fprintf(stderr, "--self-test requires --resources DIR\n");
            return 2;
        }
        return self_test(resources);
    }

    if (!start_sdl(&app)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "iPhone OS 1.0", app.status,
                                 app.window);
        SDL_Quit();
        return 1;
    }
    app.rgb = (uint8_t *)malloc(RGB_BYTES);
    if (!app.rgb || !configure_paths(&app, resources) || !initialize_guest(&app)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "iPhone OS 1.0",
                                 app.rgb ? app.status : "Not enough memory for the guest display.",
                                 app.window);
        free(app.rgb);
        SDL_Quit();
        return 1;
    }
    app.running = true;
    app.paused = false;
    snprintf(app.status, sizeof app.status,
             "iPhone OS 1.0 is running. Drag to touch. F5 saves; F9 restores; F12 captures.");
    render(&app);

    while (app.running) {
        process_events(&app);
        if (!app.running) break;
        if (!app.paused) run_guest_budget(&app);
        else SDL_Delay(16u);
        render(&app);
        update_title(&app);
    }

    release_all_inputs(&app);
    (void)save_checkpoint(&app);
    if (app.audio) SDL_CloseAudioDevice(app.audio);
    if (app.screen) SDL_DestroyTexture(app.screen);
    if (app.renderer) SDL_DestroyRenderer(app.renderer);
    if (app.window) SDL_DestroyWindow(app.window);
    if (app.machine_ready) s5l8900_free(&app.machine);
    free(app.rgb);
    SDL_Quit();
    return 0;
}
