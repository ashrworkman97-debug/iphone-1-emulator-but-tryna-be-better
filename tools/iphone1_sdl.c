#include "board.h"
#include "snapshot.h"
#include "storage.h"
#include "iphone1_camera.h"
#include "iphone1_guestfs.h"
#include "iphone1_installer.h"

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
#include <sys/wait.h>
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
#define UI_PHONE_X 24
#define UI_PHONE_Y 22
#define UI_SCREEN_RECT ((SDL_Rect){UI_PHONE_X + 30, UI_PHONE_Y + 105, 320, 480})
#define UI_STORAGE_CARD ((SDL_Rect){440, 22, 390, 716})
#define UI_CAMERA_CARD ((SDL_Rect){845, 22, 410, 716})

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
    uint64_t contact_make_frame_target[MTZ2_CONTACT_MAX + 1u];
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

/* Export the actual HFSX RAM disk backing the running guest's root volume.
 * This copies a point-in-time image; it does not mutate the guest or its RAM. */
static bool write_guest_volume_file(const uint8_t *ram, size_t ram_size,
                                    const iphone1_guest_volume_t *volume,
                                    const char *path) {
    if (!ram || !volume || !path || !*path ||
        volume->offset > ram_size || volume->size > ram_size - volume->offset)
        return false;
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    const uint8_t *source = ram + volume->offset;
    size_t remaining = volume->size;
    bool ok = true;
    while (remaining) {
        size_t chunk = remaining < 65536u ? remaining : 65536u;
        if (fwrite(source, 1u, chunk, file) != chunk) {
            ok = false;
            break;
        }
        source += chunk;
        remaining -= chunk;
    }
    if (fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (!ok) (void)remove(path);
    return ok;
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
    memset(app->contact_make_frame_target, 0, sizeof app->contact_make_frame_target);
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
static bool enqueue_touch(app_t *app, const touch_state_t *next);
static void schedule_button_release(app_t *app, unsigned which, bool force);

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

static int ui_phone_button(int x, int y);

static bool map_guest_screen_point(int x, int y, bool clamp,
                                      uint16_t *guest_x, uint16_t *guest_y) {
    SDL_Rect screen = UI_SCREEN_RECT;
    if (!guest_x || !guest_y) return false;
    if (!clamp && (x < screen.x || y < screen.y ||
                   x >= screen.x + screen.w || y >= screen.y + screen.h)) return false;
    if (x < screen.x) x = screen.x;
    if (x >= screen.x + screen.w) x = screen.x + screen.w - 1;
    if (y < screen.y) y = screen.y;
    if (y >= screen.y + screen.h) y = screen.y + screen.h - 1;
    *guest_x = (uint16_t)(x - screen.x);
    *guest_y = (uint16_t)(y - screen.y);
    return true;
}

static bool write_test_file(const char *path, const char *contents, mode_t mode) {
    FILE *file = fopen(path,"wb");
    if (!file) return false;
    size_t length = strlen(contents);
    bool ok = fwrite(contents,1,length,file) == length;
    if (fclose(file) != 0) ok = false;
    if (ok && chmod(path,mode) != 0) ok = false;
    return ok;
}

static bool create_test_ipa(const char *temp_dir, char *ipa_path, size_t capacity) {
    char work[PATH_MAX], payload[PATH_MAX], app[PATH_MAX];
    char info[PATH_MAX], executable[PATH_MAX];
    if (!path_join(work,sizeof work,temp_dir,"ipa-test") ||
        !path_join(payload,sizeof payload,work,"Payload") ||
        !path_join(app,sizeof app,payload,"NativeProbe.app") ||
        !path_join(info,sizeof info,app,"Info.plist") ||
        !path_join(executable,sizeof executable,app,"NativeProbe") ||
        !path_join(ipa_path,capacity,temp_dir,"NativeProbe.ipa")) return false;
    if (mkdir(work,0700) != 0 || mkdir(payload,0700) != 0 ||
        mkdir(app,0700) != 0) return false;
    static const char plist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict>"
        "<key>CFBundleIdentifier</key><string>test.nativeprobe</string>"
        "<key>CFBundleExecutable</key><string>NativeProbe</string>"
        "<key>CFBundleName</key><string>NativeProbe</string>"
        "<key>CFBundlePackageType</key><string>APPL</string>"
        "</dict></plist>";
    if (!write_test_file(info,plist,0644) ||
        !write_test_file(executable,"native IPA install self-test\n",0755)) return false;
    pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) {
        execl("/usr/bin/ditto","ditto","-c","-k","--sequesterRsrc",
              "--keepParent",payload,ipa_path,(char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(child,&status,0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int self_test(const char *resources) {
    app_t app;
    char snapshot[PATH_MAX], nand[PATH_MAX], ppm[PATH_MAX];
    char guest_volume_path[PATH_MAX];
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
    iphone1_guest_volume_t guest_volume;
    struct stat guest_volume_stat;
    if (!iphone1_guest_volume_find(app.machine.ram, app.machine.ram_size,
                                   &guest_volume) ||
        guest_volume.size < (size_t)(100u * 1024u * 1024u) ||
        !path_join(guest_volume_path, sizeof guest_volume_path, temp,
                   "guest-rootfs.img") ||
        !write_guest_volume_file(app.machine.ram, app.machine.ram_size,
                                 &guest_volume, guest_volume_path) ||
        stat(guest_volume_path, &guest_volume_stat) != 0 ||
        guest_volume_stat.st_size < 0 ||
        (uint64_t)guest_volume_stat.st_size != (uint64_t)guest_volume.size) {
        fprintf(stderr, "FAIL could not locate and export the actual guest HFSX root volume\n");
        s5l8900_free(&app.machine);
        return 2;
    }
    printf("PASS actual guest HFSX root volume exported (%zu MiB from RAM offset 0x%zx)\n",
           guest_volume.size / (1024u * 1024u), guest_volume.offset);
    (void)remove(guest_volume_path);
    char test_ipa[PATH_MAX], installed_bundle[128], install_message[192];
    iphone1_guest_volume_t verified_volume;
    if (!create_test_ipa(temp,test_ipa,sizeof test_ipa) ||
        !iphone1_installer_install_ipa(test_ipa,app.machine.ram,app.machine.ram_size,
                                       &guest_volume,installed_bundle,sizeof installed_bundle,
                                       install_message,sizeof install_message) ||
        strcmp(installed_bundle,"NativeProbe.app") != 0 ||
        !strstr(install_message,"/Applications") ||
        !iphone1_guest_volume_find(app.machine.ram,app.machine.ram_size,&verified_volume) ||
        verified_volume.offset != guest_volume.offset ||
        verified_volume.size != guest_volume.size) {
        fprintf(stderr,"FAIL real IPA installation into guest /Applications: %s\n",
                install_message[0] ? install_message : "installer did not preserve the guest volume");
        s5l8900_free(&app.machine);
        return 2;
    }
    printf("PASS IPA bundle installed into guest /Applications and written back to RAM (%s)\n",
           installed_bundle);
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

    uint16_t guest_x = 0u, guest_y = 0u;
    if (ui_phone_button(UI_PHONE_X + 190,UI_PHONE_Y + 650) != S5L_BUTTON_MENU ||
        ui_phone_button(UI_PHONE_X + 340,UI_PHONE_Y) != S5L_BUTTON_HOLD ||
        ui_phone_button(UI_PHONE_X,UI_PHONE_Y + 155) != S5L_BUTTON_VOLUP ||
        ui_phone_button(UI_PHONE_X,UI_PHONE_Y + 205) != S5L_BUTTON_VOLDOWN ||
        !map_guest_screen_point(UI_SCREEN_RECT.x,UI_SCREEN_RECT.y,false,&guest_x,&guest_y) ||
        guest_x != 0u || guest_y != 0u ||
        !map_guest_screen_point(UI_SCREEN_RECT.x+319,UI_SCREEN_RECT.y+479,false,&guest_x,&guest_y) ||
        guest_x != 319u || guest_y != 479u ||
        map_guest_screen_point(UI_PHONE_X,UI_PHONE_Y,false,&guest_x,&guest_y)) {
        fprintf(stderr, "FAIL phone bezel hit testing does not map the display to 320x480 guest coordinates\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }

    uint64_t touch_reads = app.machine.mtz1.frames_read;
    touch_state_t contact_down = {0};
    contact_down.count = 1u;
    contact_down.contacts[0] = (s5l_mt_contact_t){
        1u,MTZ2_PHASE_TOUCHING,160u,315u,255u,8u,8u
    };
    if (!enqueue_touch(&app,&contact_down)) {
        fprintf(stderr, "FAIL native touchscreen make report was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    bool make_read = false;
    for (unsigned attempt = 0u; attempt < 256u; attempt++) {
        arm_status_t touch_status = ARM_OK;
        (void)s5l8900_run(&app.machine,500000u,&touch_status);
        if (touch_status != ARM_OK) break;
        update_input_releases(&app);
        if (app.machine.mtz1.frames_read > touch_reads) { make_read = true; break; }
    }
    if (!make_read) {
        fprintf(stderr, "FAIL guest did not consume the queued touchscreen make report (queued=%llu read=%llu)\n",
                (unsigned long long)app.machine.mtz1.frames_queued,
                (unsigned long long)app.machine.mtz1.frames_read);
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }

    uint64_t tap_read_target = app.machine.mtz1.frames_read + 1u;
    touch_state_t contact_up = {0};
    if (!enqueue_touch(&app,&contact_up)) {
        fprintf(stderr, "FAIL native touchscreen tap release was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    for (unsigned attempt = 0u; attempt < 256u &&
         (app.touch_queue_count || app.machine.mtz1.held_n ||
          app.machine.mtz1.pending_len || app.machine.mtz1.lift_pending); attempt++) {
        arm_status_t touch_status = ARM_OK;
        (void)s5l8900_run(&app.machine,500000u,&touch_status);
        if (touch_status != ARM_OK) break;
        update_input_releases(&app);
    }
    if (app.touch_queue_count || app.machine.mtz1.held_n ||
        app.machine.mtz1.pending_len || app.machine.mtz1.lift_pending ||
        app.machine.mtz1.frames_read < tap_read_target) {
        fprintf(stderr, "FAIL a tap without pointer movement did not produce a guest-consumed lift report\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }

    touch_reads = app.machine.mtz1.frames_read;
    if (!enqueue_touch(&app,&contact_down)) {
        fprintf(stderr, "FAIL drag touchscreen down report was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    make_read = false;
    for (unsigned attempt = 0u; attempt < 256u; attempt++) {
        arm_status_t touch_status = ARM_OK;
        (void)s5l8900_run(&app.machine,500000u,&touch_status);
        if (touch_status != ARM_OK) break;
        update_input_releases(&app);
        if (app.machine.mtz1.frames_read > touch_reads) { make_read = true; break; }
    }
    if (!make_read) {
        fprintf(stderr, "FAIL guest did not consume drag touchscreen down report\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }

    touch_state_t contact_move = contact_down;
    contact_move.contacts[0].x = 174u;
    contact_move.contacts[0].y = 322u;
    if (!enqueue_touch(&app,&contact_move)) {
        fprintf(stderr, "FAIL native touchscreen motion report was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    uint64_t move_target = app.machine.mtz1.frames_read + 1u;
    for (unsigned attempt = 0u; attempt < 128u &&
         app.machine.mtz1.frames_read < move_target; attempt++) {
        arm_status_t touch_status = ARM_OK;
        (void)s5l8900_run(&app.machine,500000u,&touch_status);
        if (touch_status != ARM_OK) break;
        update_input_releases(&app);
    }
    if (app.machine.mtz1.frames_read < move_target) {
        fprintf(stderr, "FAIL guest did not consume the touchscreen motion report\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }

    if (!enqueue_touch(&app,&contact_up)) {
        fprintf(stderr, "FAIL native touchscreen drag lift report was rejected\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    for (unsigned attempt = 0u; attempt < 256u &&
         (app.touch_queue_count || app.machine.mtz1.held_n ||
          app.machine.mtz1.pending_len || app.machine.mtz1.lift_pending); attempt++) {
        arm_status_t touch_status = ARM_OK;
        (void)s5l8900_run(&app.machine,500000u,&touch_status);
        if (touch_status != ARM_OK) break;
        update_input_releases(&app);
    }
    if (app.touch_queue_count || app.machine.mtz1.held_n ||
        app.machine.mtz1.pending_len || app.machine.mtz1.lift_pending) {
        fprintf(stderr, "FAIL guest did not consume the queued touchscreen drag lift report\n");
        s5l8900_free(&app.machine);
        free(app.rgb);
        return 2;
    }
    printf("PASS guest consumed a tap with no pointer movement and its lift report\n");
    printf("PASS guest consumed native touchscreen down, drag, and lift reports\n");
    printf("PASS physical Home button press and release reached the GPIO model\n");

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
            if ((old_mask & ~new_mask & (1u << id)) &&
                app->contact_make_frame_target[id] &&
                app->machine.mtz1.frames_read < app->contact_make_frame_target[id])
                goto buttons;
        }
        if (!s5l8900_set_touch(&app->machine, next->contacts, next->count))
            break;
        for (unsigned id = 1u; id <= MTZ2_CONTACT_MAX; id++) {
            if (new_mask & ~old_mask & (1u << id)) {
                app->contact_down_ticks[id] = app->machine.timer.ticks;
                app->contact_make_frame_target[id] =
                    app->machine.mtz1.firmware ? app->machine.mtz1.frames_queued : 0u;
            } else if (old_mask & ~new_mask & (1u << id)) {
                app->contact_make_frame_target[id] = 0u;
            }
        }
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

static bool ui_point(SDL_Renderer *renderer, int wx, int wy, int *x, int *y) {
    float lx = 0.0f, ly = 0.0f;
    if (!renderer || !x || !y) return false;
    SDL_RenderWindowToLogical(renderer, wx, wy, &lx, &ly);
    *x = (int)lx;
    *y = (int)ly;
    return true;
}

static bool ui_inside(SDL_Rect rect, int x, int y) {
    return x >= rect.x && y >= rect.y &&
           x < rect.x + rect.w && y < rect.y + rect.h;
}

static int ui_phone_button(int x, int y) {
    int dx = x - (UI_PHONE_X + 190);
    int dy = y - (UI_PHONE_Y + 650);
    if (dx * dx + dy * dy <= 39 * 39) return S5L_BUTTON_MENU;
    if (ui_inside((SDL_Rect){UI_PHONE_X + 308, UI_PHONE_Y - 3, 70, 20}, x, y))
        return S5L_BUTTON_HOLD;
    if (ui_inside((SDL_Rect){UI_PHONE_X - 8, UI_PHONE_Y + 139, 20, 36}, x, y))
        return S5L_BUTTON_VOLUP;
    if (ui_inside((SDL_Rect){UI_PHONE_X - 8, UI_PHONE_Y + 188, 20, 36}, x, y))
        return S5L_BUTTON_VOLDOWN;
    if (ui_inside((SDL_Rect){UI_PHONE_X - 8, UI_PHONE_Y + 90, 20, 35}, x, y))
        return S5L_BUTTON_RINGERAB;
    return -1;
}

static void set_touch_from_window(app_t *app, int window_x, int window_y, bool down) {
    int x = 0, y = 0;
    SDL_Rect screen = UI_SCREEN_RECT;
    if (!ui_point(app->renderer, window_x, window_y, &x, &y)) return;
    if (!down && !app->mouse_down) return;
    if (down && !app->mouse_down && !ui_inside(screen, x, y)) return;

    uint16_t guest_x = 0u, guest_y = 0u;
    if (!map_guest_screen_point(x, y, true, &guest_x, &guest_y)) return;

    touch_state_t next = {0};
    if (down) {
        next.count = 1u;
        next.contacts[0] = (s5l_mt_contact_t){
            1u, MTZ2_PHASE_TOUCHING, guest_x, guest_y, 255u, 8u, 8u
        };
        app->mouse_down = true;
    } else {
        app->mouse_down = false;
    }
    (void)enqueue_touch(app, &next);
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

static void ui_mouse_action(app_t *app, int x, int y);
static void install_ipa_file(app_t *app, const char *source_path);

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
                if (event.button.button == SDL_BUTTON_LEFT) {
                    int x = 0, y = 0;
                    if (!ui_point(app->renderer, event.button.x, event.button.y, &x, &y))
                        break;
                    if (ui_inside(UI_SCREEN_RECT, x, y)) {
                        set_touch_from_window(app, event.button.x, event.button.y, true);
                    } else {
                        int which = ui_phone_button(x, y);
                        if (which == S5L_BUTTON_RINGERAB) {
                            (void)press_button(app, S5L_BUTTON_RINGERAB);
                        } else if (which >= 0) {
                            if (press_button(app, (unsigned)which)) {
                                app->mouse_button_active = true;
                                app->mouse_button_which = (unsigned)which;
                            }
                        } else {
                            ui_mouse_action(app, x, y);
                        }
                    }
                }
                break;
            case SDL_MOUSEMOTION:
                if (app->mouse_down)
                    set_touch_from_window(app, event.motion.x, event.motion.y, true);
                break;
            case SDL_MOUSEBUTTONUP:
                if (event.button.button == SDL_BUTTON_LEFT) {
                    if (app->mouse_down)
                        set_touch_from_window(app, event.button.x, event.button.y, false);
                    if (app->mouse_button_active) {
                        schedule_button_release(app, app->mouse_button_which, false);
                        app->mouse_button_active = false;
                    }
                }
                break;
            case SDL_DROPFILE:
                if (event.drop.file) {
                    install_ipa_file(app, event.drop.file);
                    SDL_free(event.drop.file);
                }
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

typedef struct {
    char ch;
    uint8_t rows[7];
} ui_glyph_t;

static const ui_glyph_t ui_glyphs[] = {
    {'A',{14,17,17,31,17,17,17}}, {'B',{30,17,17,30,17,17,30}},
    {'C',{14,17,16,16,16,17,14}}, {'D',{30,17,17,17,17,17,30}},
    {'E',{31,16,16,30,16,16,31}}, {'F',{31,16,16,30,16,16,16}},
    {'G',{14,17,16,23,17,17,15}}, {'H',{17,17,17,31,17,17,17}},
    {'I',{14,4,4,4,4,4,14}}, {'J',{7,2,2,2,18,18,12}},
    {'K',{17,18,20,24,20,18,17}}, {'L',{16,16,16,16,16,16,31}},
    {'M',{17,27,21,21,17,17,17}}, {'N',{17,25,21,19,17,17,17}},
    {'O',{14,17,17,17,17,17,14}}, {'P',{30,17,17,30,16,16,16}},
    {'Q',{14,17,17,17,21,18,13}}, {'R',{30,17,17,30,20,18,17}},
    {'S',{15,16,16,14,1,1,30}}, {'T',{31,4,4,4,4,4,4}},
    {'U',{17,17,17,17,17,17,14}}, {'V',{17,17,17,17,17,10,4}},
    {'W',{17,17,17,21,21,21,10}}, {'X',{17,17,10,4,10,17,17}},
    {'Y',{17,17,10,4,4,4,4}}, {'Z',{31,1,2,4,8,16,31}},
    {'0',{14,17,19,21,25,17,14}}, {'1',{4,12,4,4,4,4,14}},
    {'2',{14,17,1,2,4,8,31}}, {'3',{30,1,1,14,1,1,30}},
    {'4',{2,6,10,18,31,2,2}}, {'5',{31,16,16,30,1,1,30}},
    {'6',{14,16,16,30,17,17,14}}, {'7',{31,1,2,4,8,8,8}},
    {'8',{14,17,17,14,17,17,14}}, {'9',{14,17,17,15,1,1,14}},
    {'.',{0,0,0,0,0,12,12}}, {':',{0,12,12,0,12,12,0}},
    {'-',{0,0,0,31,0,0,0}}, {'/',{1,2,2,4,8,8,16}},
    {'+',{0,4,4,31,4,4,0}}, {'?',{14,17,1,2,4,0,4}},
    {'(',{2,4,8,8,8,4,2}}, {')',{8,4,2,2,2,4,8}},
    {'%',{17,2,4,8,16,17,0}}, {'_',{0,0,0,0,0,0,31}},
    {'!',{4,4,4,4,4,0,4}}, {'=',{0,31,0,31,0,0,0}},
    {' ',{0,0,0,0,0,0,0}}
};

static const uint8_t *ui_glyph(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    for (size_t i = 0; i < sizeof ui_glyphs / sizeof ui_glyphs[0]; i++)
        if (ui_glyphs[i].ch == ch) return ui_glyphs[i].rows;
    for (size_t i = 0; i < sizeof ui_glyphs / sizeof ui_glyphs[0]; i++)
        if (ui_glyphs[i].ch == '?') return ui_glyphs[i].rows;
    return ui_glyphs[sizeof ui_glyphs / sizeof ui_glyphs[0] - 1u].rows;
}

static void ui_text(SDL_Renderer *r, int x, int y, const char *text,
                    int scale, SDL_Color color) {
    if (!text || scale < 1) return;
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, color.a);
    for (const char *p = text; *p; p++, x += 6 * scale) {
        const uint8_t *rows = ui_glyph(*p);
        for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5; col++)
                if (rows[row] & (1u << (4 - col))) {
                    SDL_Rect dot = {x + col * scale, y + row * scale, scale, scale};
                    SDL_RenderFillRect(r, &dot);
                }
    }
}

static void ui_text_fit(SDL_Renderer *r, int x, int y, const char *text,
                        size_t max_chars, SDL_Color color) {
    char visible[128];
    if (max_chars >= sizeof visible) max_chars = sizeof visible - 1u;
    snprintf(visible,sizeof visible,"%.*s",(int)max_chars,text ? text : "");
    ui_text(r,x,y,visible,1,color);
}

static void ui_fill(SDL_Renderer *r, SDL_Rect rect, SDL_Color color) {
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, color.a);
    SDL_RenderFillRect(r, &rect);
}

static void ui_outline(SDL_Renderer *r, SDL_Rect rect, SDL_Color color) {
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, color.a);
    SDL_RenderDrawRect(r, &rect);
    rect.x++; rect.y++; rect.w -= 2; rect.h -= 2;
    if (rect.w > 0 && rect.h > 0) SDL_RenderDrawRect(r, &rect);
}

static void ui_round_fill(SDL_Renderer *r, SDL_Rect rect, int radius, SDL_Color color) {
    if (radius < 1) { ui_fill(r, rect, color); return; }
    if (radius > rect.w / 2) radius = rect.w / 2;
    if (radius > rect.h / 2) radius = rect.h / 2;
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, color.a);
    for (int row = 0; row < rect.h; row++) {
        int dy = row < radius ? radius - row :
                 row >= rect.h - radius ? row - (rect.h - radius - 1) : 0;
        int inset = 0;
        while (inset < radius &&
               (radius - inset) * (radius - inset) + dy * dy > radius * radius)
            inset++;
        SDL_RenderDrawLine(r, rect.x + inset, rect.y + row,
                           rect.x + rect.w - inset - 1, rect.y + row);
    }
}

static void ui_circle(SDL_Renderer *r, int cx, int cy, int radius,
                      SDL_Color color, bool outline) {
    SDL_SetRenderDrawColor(r, color.r, color.g, color.b, color.a);
    if (!outline) {
        for (int dy = -radius; dy <= radius; dy++) {
            int dx = radius;
            while (dx > 0 && dx * dx + dy * dy > radius * radius) dx--;
            SDL_RenderDrawLine(r, cx - dx, cy + dy, cx + dx, cy + dy);
        }
    } else {
        int x = radius, y = 0, error = 1 - radius;
        while (x >= y) {
            SDL_RenderDrawPoint(r,cx+x,cy+y); SDL_RenderDrawPoint(r,cx+y,cy+x);
            SDL_RenderDrawPoint(r,cx-y,cy+x); SDL_RenderDrawPoint(r,cx-x,cy+y);
            SDL_RenderDrawPoint(r,cx-x,cy-y); SDL_RenderDrawPoint(r,cx-y,cy-x);
            SDL_RenderDrawPoint(r,cx+y,cy-x); SDL_RenderDrawPoint(r,cx+x,cy-y);
            y++;
            if (error < 0) error += 2 * y + 1;
            else { x--; error += 2 * (y - x) + 1; }
        }
    }
}

static void ui_button(SDL_Renderer *r, SDL_Rect rect, const char *label,
                      bool active, bool strong) {
    SDL_Color face = active ? (SDL_Color){211,226,241,255} :
                     strong ? (SDL_Color){58,106,157,255} :
                     (SDL_Color){249,250,252,255};
    SDL_Color edge = active ? (SDL_Color){112,151,187,255} :
                     (SDL_Color){192,199,207,255};
    SDL_Color ink = strong && !active ? (SDL_Color){255,255,255,255} :
                    (SDL_Color){54,64,74,255};
    ui_round_fill(r, rect, 7, face);
    ui_outline(r, rect, edge);
    int width = (int)strlen(label) * 6;
    ui_text(r, rect.x + (rect.w - width) / 2,
            rect.y + (rect.h - 7) / 2, label, 1, ink);
}

static void draw_phone(app_t *app) {
    SDL_Renderer *r = app->renderer;
    const SDL_Color silver = {180,186,189,255};
    const SDL_Color dark = {9,11,14,255};
    SDL_Rect body = {UI_PHONE_X, UI_PHONE_Y, 380, 716};
    SDL_Rect glass = {UI_PHONE_X + 5, UI_PHONE_Y + 5, 370, 706};
    SDL_Rect bezel = {UI_PHONE_X + 27, UI_PHONE_Y + 102, 326, 486};
    SDL_Rect screen = UI_SCREEN_RECT;

    ui_round_fill(r, (SDL_Rect){body.x + 4, body.y + 5, body.w, body.h},
                  48, (SDL_Color){25,29,33,65});
    ui_round_fill(r, body, 48, silver);
    ui_outline(r, body, (SDL_Color){87,94,99,255});
    ui_round_fill(r, glass, 45, dark);
    ui_outline(r, glass, (SDL_Color){58,64,69,255});
    SDL_Rect inner_glass = {glass.x + 2, glass.y + 2, glass.w - 4, glass.h - 4};
    ui_outline(r, inner_glass, (SDL_Color){8,10,13,255});
    ui_round_fill(r, bezel, 4, (SDL_Color){0,0,0,255});
    ui_outline(r, bezel, (SDL_Color){34,39,44,255});

    bool display_lit = scanout(app);
    if (display_lit)
        (void)SDL_UpdateTexture(app->screen, NULL, app->rgb, PHONE_WIDTH * 3u);
    if (display_lit && app->screen)
        (void)SDL_RenderCopy(r, app->screen, NULL, &screen);
    else
        ui_fill(r, screen, (SDL_Color){0,0,0,255});

    ui_round_fill(r, (SDL_Rect){UI_PHONE_X + 151, UI_PHONE_Y + 53, 78, 7},
                  3, (SDL_Color){3,4,5,255});
    SDL_SetRenderDrawColor(r, 45,48,52,255);
    SDL_RenderDrawLine(r, UI_PHONE_X + 157, UI_PHONE_Y + 54,
                       UI_PHONE_X + 223, UI_PHONE_Y + 54);
    ui_circle(r, UI_PHONE_X + 116, UI_PHONE_Y + 57, 6,
              (SDL_Color){12,16,20,255}, false);
    ui_circle(r, UI_PHONE_X + 116, UI_PHONE_Y + 57, 6,
              (SDL_Color){75,81,86,255}, true);

    ui_round_fill(r, (SDL_Rect){UI_PHONE_X - 4, UI_PHONE_Y + 91, 7, 34},
                  3, (SDL_Color){103,111,115,255});
    ui_round_fill(r, (SDL_Rect){UI_PHONE_X - 4, UI_PHONE_Y + 140, 7, 36},
                  3, (SDL_Color){112,120,124,255});
    ui_round_fill(r, (SDL_Rect){UI_PHONE_X - 4, UI_PHONE_Y + 189, 7, 36},
                  3, (SDL_Color){112,120,124,255});
    ui_round_fill(r, (SDL_Rect){UI_PHONE_X + 310, UI_PHONE_Y - 2, 62, 7},
                  3, (SDL_Color){112,119,123,255});

    int home_x = UI_PHONE_X + 190, home_y = UI_PHONE_Y + 650;
    ui_circle(r, home_x, home_y, 39, (SDL_Color){4,6,8,255}, false);
    ui_circle(r, home_x, home_y, 39, (SDL_Color){111,118,122,255}, true);
    ui_circle(r, home_x, home_y, 34, (SDL_Color){13,16,19,255}, false);
    SDL_Rect symbol = {home_x - 9, home_y - 9, 18, 18};
    ui_outline(r, symbol, (SDL_Color){188,193,196,255});
    SDL_SetRenderDrawColor(r, 188,193,196,255);
    SDL_RenderDrawLine(r, home_x - 8, home_y + 1, home_x + 8, home_y + 1);
}

static void draw_panel_base(SDL_Renderer *r, SDL_Rect rect,
                            const char *heading, const char *subtitle) {
    ui_round_fill(r, rect, 15, (SDL_Color){255,255,255,255});
    ui_outline(r, rect, (SDL_Color){216,220,224,255});
    ui_text(r, rect.x + 20, rect.y + 23, heading, 2,
            (SDL_Color){36,43,50,255});
    ui_text(r, rect.x + 20, rect.y + 51, subtitle, 1,
            (SDL_Color){121,129,137,255});
}

static void draw_storage_panel(app_t *app) {
    SDL_Renderer *r = app->renderer;
    SDL_Rect card = UI_STORAGE_CARD;
    draw_panel_base(r, card, "IPHONE STORAGE", "Manage app packages and emulated flash");

    ui_button(r, (SDL_Rect){456,91,82,34}, app->paused ? "RESUME" : "PAUSE",
              app->paused, false);
    ui_button(r, (SDL_Rect){544,91,80,34}, "SAVE", false, false);
    ui_button(r, (SDL_Rect){630,91,82,34}, "RESTORE", false, false);
    ui_button(r, (SDL_Rect){718,91,96,34}, "SCREENSHOT", false, false);

    ui_button(r, (SDL_Rect){460,145,174,36}, "USER FRIENDLY",
              !app->storage_full_mode, !app->storage_full_mode);
    ui_button(r, (SDL_Rect){638,145,174,36}, "FULL ACCESS",
              app->storage_full_mode, app->storage_full_mode);

    if (!app->storage_full_mode) {
        SDL_Rect drop = {460,198,352,164};
        ui_round_fill(r, drop, 10, (SDL_Color){248,250,252,255});
        ui_outline(r, drop, (SDL_Color){164,181,198,255});
        for (int px = drop.x + 10; px < drop.x + drop.w - 8; px += 14) {
            SDL_SetRenderDrawColor(r, 99,132,165,255);
            SDL_RenderDrawLine(r, px, drop.y, px + 6, drop.y);
            SDL_RenderDrawLine(r, px, drop.y + drop.h - 1, px + 6, drop.y + drop.h - 1);
        }
        for (int py = drop.y + 10; py < drop.y + drop.h - 8; py += 14) {
            SDL_SetRenderDrawColor(r, 99,132,165,255);
            SDL_RenderDrawLine(r, drop.x, py, drop.x, py + 6);
            SDL_RenderDrawLine(r, drop.x + drop.w - 1, py, drop.x + drop.w - 1, py + 6);
        }
        ui_text(r, 536,240,"INSTALL AN IPA",2,(SDL_Color){49,65,81,255});
        ui_text(r, 502,267,"COPY THE APP INTO THE IPHONE",1,(SDL_Color){117,128,140,255});
        ui_button(r, (SDL_Rect){460,376,352,40}, "CHOOSE IPA & INSTALL", false, true);
        ui_text(r,461,444,"DESTINATION: /APPLICATIONS ON THE PHONE",1,(SDL_Color){72,85,98,255});
        ui_text(r,461,464,"WRITES TO THE GUEST HFSX ROOT VOLUME.",1,(SDL_Color){72,85,98,255});
        ui_text_fit(r,461,514,app->storage_message,56u,(SDL_Color){65,103,139,255});
        ui_text(r,461,575,"APPS MUST SUPPORT THE ORIGINAL ARMV6 IPHONE.",1,(SDL_Color){94,103,112,255});
    } else {
        SDL_Rect note = {460,198,352,165};
        ui_round_fill(r,note,9,(SDL_Color){246,247,249,255});
        ui_outline(r,note,(SDL_Color){218,222,226,255});
        ui_text(r,477,218,"LIVE GUEST SYSTEM VOLUME",2,(SDL_Color){50,60,70,255});
        ui_text(r,477,250,"THE PHONE BOOTS FROM AN HFSX RAM DISK.",1,(SDL_Color){93,104,115,255});
        ui_text(r,477,270,"EXPORT A COPY OF THAT ACTUAL VOLUME.",1,(SDL_Color){93,104,115,255});
        ui_button(r,(SDL_Rect){460,377,352,42},"EXPORT GUEST SYSTEM IMAGE (.IMG)",false,true);
        ui_button(r,(SDL_Rect){460,428,352,36},"OPEN APP DATA FOLDER",false,false);
        ui_button(r,(SDL_Rect){460,475,352,36},"EXPORT RAW NAND BACKUP (.BIN)",false,false);
        ui_text(r,461,526,"GUEST IMAGE IS A POINT-IN-TIME COPY.",1,(SDL_Color){94,103,112,255});
        ui_text(r,461,544,"IPA INSTALLS WRITE TO THE LIVE RAM DISK.",1,(SDL_Color){94,103,112,255});
        ui_text_fit(r,461,588,app->storage_message,56u,(SDL_Color){65,103,139,255});
    }
}

static void draw_camera_panel(app_t *app) {
    SDL_Renderer *r = app->renderer;
    draw_panel_base(r,UI_CAMERA_CARD,"CAMERA SOURCE","Mac webcam input to the iPhone sensor");
    SDL_Rect frame = {890,117,320,240};
    ui_round_fill(r,(SDL_Rect){884,111,332,252},7,(SDL_Color){21,25,29,255});
    if (app->camera_preview && app->camera_state == 2)
        (void)SDL_RenderCopy(r,app->camera_preview,NULL,&frame);
    else {
        ui_round_fill(r,frame,3,(SDL_Color){11,14,17,255});
        ui_text(r,970,222,"CAMERA IS OFF",2,(SDL_Color){129,141,153,255});
    }
    ui_text_fit(r,870,388,app->camera_message,58u,(SDL_Color){71,93,114,255});
    ui_button(r,(SDL_Rect){870,441,360,42},"CONNECT WEBCAM",app->camera_state == 1,true);
    ui_button(r,(SDL_Rect){870,493,360,42},"DISCONNECT",false,false);
    ui_text(r,870,558,"CAMERA PERMISSION IS ONLY REQUESTED",1,(SDL_Color){92,100,108,255});
    ui_text(r,870,576,"AFTER YOU PRESS CONNECT.",1,(SDL_Color){92,100,108,255});
    ui_text(r,870,612,"320 X 240 FRAMES FEED THE MT9D112",1,(SDL_Color){92,100,108,255});
    ui_text(r,870,630,"SENSOR. CIF AND CAMERA ROLL ARE",1,(SDL_Color){92,100,108,255});
    ui_text(r,870,648,"NOT CONNECTED YET.",1,(SDL_Color){92,100,108,255});
}

static void update_camera(app_t *app) {
    char message[192];
    int state = iphone1_camera_poll(message,sizeof message);
    app->camera_state = state;
    snprintf(app->camera_message,sizeof app->camera_message,"%s",message);
    if (state == 2 && app->camera_rgba) {
        int fresh = iphone1_camera_read(app->camera_rgba,CAMERA_BYTES);
        if (fresh > 0) {
            if (app->camera_preview)
                (void)SDL_UpdateTexture(app->camera_preview,NULL,app->camera_rgba,
                                        CAMERA_WIDTH * 4u);
            if (app->machine.camera_sensor)
                (void)s5l_mt9d112_set_host_frame(app->machine.camera_sensor,
                                                 app->camera_rgba,CAMERA_WIDTH,CAMERA_HEIGHT);
        }
    } else if (state != 2 && app->machine.camera_sensor) {
        s5l_mt9d112_clear_host_frame(app->machine.camera_sensor);
    }
}

static void render(app_t *app) {
    update_camera(app);
    SDL_SetRenderDrawColor(app->renderer,238,241,244,255);
    SDL_RenderClear(app->renderer);
    draw_phone(app);
    draw_storage_panel(app);
    draw_camera_panel(app);
    SDL_RenderPresent(app->renderer);
}


static void install_ipa_file(app_t *app, const char *source_path) {
    if (!source_path || !*source_path) return;
    const char *name = strrchr(source_path,'/');
    name = name ? name + 1 : source_path;
    size_t length = strlen(name);
    if (length <= 4u || strcasecmp(name + length - 4u,".ipa") != 0) {
        snprintf(app->storage_message,sizeof app->storage_message,
                 "Choose a file ending in .ipa.");
        return;
    }
    iphone1_guest_volume_t volume;
    if (!iphone1_guest_volume_find(app->machine.ram,app->machine.ram_size,&volume)) {
        snprintf(app->storage_message,sizeof app->storage_message,
                 "The running guest HFSX volume could not be located.");
        return;
    }
    char bundle[128], message[192];
    if (!iphone1_installer_install_ipa(source_path,app->machine.ram,
                                       app->machine.ram_size,&volume,
                                       bundle,sizeof bundle,message,sizeof message)) {
        snprintf(app->storage_message,sizeof app->storage_message,"%s",message);
        return;
    }
    if (!save_checkpoint(app)) {
        snprintf(app->storage_message,sizeof app->storage_message,
                 "Installed %s, but saving the phone failed: %.75s",
                 bundle,app->status);
        return;
    }
    snprintf(app->storage_message,sizeof app->storage_message,
             "Installed %s in /Applications. Phone state saved.",bundle);
}

static bool choose_ipa_file(char *path, size_t capacity) {
#ifdef __APPLE__
    FILE *pipe = popen("/usr/bin/osascript -e 'POSIX path of (choose file with prompt \"Choose an iPhone IPA package\")'","r");
    if (!pipe) return false;
    size_t used = 0u;
    while (used + 1u < capacity) {
        size_t n = fread(path + used,1,capacity - used - 1u,pipe);
        used += n;
        if (!n) break;
    }
    int result = pclose(pipe);
    path[used] = '\0';
    while (used && (path[used-1u] == '\n' || path[used-1u] == '\r'))
        path[--used] = '\0';
    return result == 0 && used > 0u;
#else
    (void)path; (void)capacity;
    return false;
#endif
}

static void open_in_finder(const char *path) {
#ifdef __APPLE__
    pid_t child = fork();
    if (child == 0) {
        execl("/usr/bin/open","open",path,(char *)NULL);
        _exit(127);
    }
#else
    (void)path;
#endif
}

static void export_guest_volume_image(app_t *app) {
    const char *home = getenv("HOME");
    char desktop[PATH_MAX], path[PATH_MAX], stamp[32];
    time_t now = time(NULL);
    struct tm current;
    iphone1_guest_volume_t volume;
    if (!iphone1_guest_volume_find(app->machine.ram, app->machine.ram_size,
                                   &volume)) {
        snprintf(app->storage_message, sizeof app->storage_message,
                 "Could not locate the live guest HFSX root volume.");
        return;
    }
    if (!home) {
        snprintf(app->storage_message, sizeof app->storage_message,
                 "Could not locate the Desktop folder.");
        return;
    }
    int desktop_length = snprintf(desktop, sizeof desktop, "%s/Desktop", home);
    if (desktop_length < 0 || (size_t)desktop_length >= sizeof desktop) {
        snprintf(app->storage_message, sizeof app->storage_message,
                 "Desktop folder path is too long.");
        return;
    }
    localtime_r(&now, &current);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &current);
    path[0] = '\0';
    for (unsigned suffix = 0u; suffix < 1000u; suffix++) {
        int n = suffix == 0u ?
            snprintf(path, sizeof path,
                     "%s/iPhone-OS-1-Guest-RootFS-%s.img", desktop, stamp) :
            snprintf(path, sizeof path,
                     "%s/iPhone-OS-1-Guest-RootFS-%s-%u.img", desktop, stamp, suffix);
        if (n < 0 || (size_t)n >= sizeof path) break;
        if (!file_exists(path)) break;
        path[0] = '\0';
    }
    if (!path[0]) {
        snprintf(app->storage_message, sizeof app->storage_message,
                 "Could not choose a unique guest image filename.");
        return;
    }
    if (!write_guest_volume_file(app->machine.ram, app->machine.ram_size,
                                 &volume, path)) {
        snprintf(app->storage_message, sizeof app->storage_message,
                 "Guest filesystem export failed: %s", strerror(errno));
        return;
    }
    snprintf(app->storage_message, sizeof app->storage_message,
             "Exported the real guest HFSX volume (%zu MiB) to Desktop.",
             volume.size / (1024u * 1024u));
    open_in_finder(desktop);
}

static void export_nand_image(app_t *app) {
    const char *home = getenv("HOME");
    char path[PATH_MAX], stamp[32];
    time_t now = time(NULL);
    struct tm current;
    localtime_r(&now,&current);
    strftime(stamp,sizeof stamp,"%Y%m%d-%H%M%S",&current);
    int n = home ? snprintf(path,sizeof path,"%s/Desktop/iPhone-OS-1-NAND-%s.bin",home,stamp) : -1;
    if (!home || n < 0 || (size_t)n >= sizeof path ||
        storage_save_sparse_nand(app->machine.nand,path) != STORAGE_OK) {
        snprintf(app->storage_message,sizeof app->storage_message,
                 "NAND export failed. Check the Desktop and app data folder.");
        return;
    }
    snprintf(app->storage_message,sizeof app->storage_message,
             "NAND image exported to the Desktop.");
    open_in_finder(path);
}

static void ui_mouse_action(app_t *app, int x, int y) {
    if (ui_inside((SDL_Rect){456,91,82,34},x,y)) {
        app->paused = !app->paused;
        if (app->audio) SDL_PauseAudioDevice(app->audio,app->paused ? 1 : 0);
        snprintf(app->status,sizeof app->status,"%s",app->paused ? "Paused." : "Resumed.");
    } else if (ui_inside((SDL_Rect){544,91,80,34},x,y)) {
        if (save_checkpoint(app))
            snprintf(app->storage_message,sizeof app->storage_message,"Machine snapshot and NAND saved.");
        else
            snprintf(app->storage_message,sizeof app->storage_message,"Save failed: %.130s",app->status);
    } else if (ui_inside((SDL_Rect){630,91,82,34},x,y)) {
        if (reload_checkpoint(app))
            snprintf(app->storage_message,sizeof app->storage_message,"Saved iPhone restored.");
        else
            snprintf(app->storage_message,sizeof app->storage_message,"Restore failed: %.130s",app->status);
    } else if (ui_inside((SDL_Rect){718,91,96,34},x,y)) {
        make_screenshot(app);
        snprintf(app->storage_message,sizeof app->storage_message,"Screenshot requested (F12 also works).");
    } else if (ui_inside((SDL_Rect){460,145,174,36},x,y)) {
        app->storage_full_mode = false;
    } else if (ui_inside((SDL_Rect){638,145,174,36},x,y)) {
        app->storage_full_mode = true;
    } else if (!app->storage_full_mode &&
               ui_inside((SDL_Rect){460,376,352,40},x,y)) {
        char path[PATH_MAX];
        if (choose_ipa_file(path,sizeof path)) install_ipa_file(app,path);
        else snprintf(app->storage_message,sizeof app->storage_message,
                      "Choose cancelled. Drag an IPA onto this window instead.");
    } else if (app->storage_full_mode &&
               ui_inside((SDL_Rect){460,377,352,42},x,y)) {
        export_guest_volume_image(app);
    } else if (app->storage_full_mode &&
               ui_inside((SDL_Rect){460,428,352,36},x,y)) {
        open_in_finder(app->profile_dir);
    } else if (app->storage_full_mode &&
               ui_inside((SDL_Rect){460,475,352,36},x,y)) {
        export_nand_image(app);
    } else if (ui_inside((SDL_Rect){870,441,360,42},x,y)) {
        int result = iphone1_camera_start();
        char message[192];
        app->camera_state = iphone1_camera_poll(message,sizeof message);
        snprintf(app->camera_message,sizeof app->camera_message,"%s",
                 result < 0 ? message : "Waiting for camera permission and capture startup...");
    } else if (ui_inside((SDL_Rect){870,493,360,42},x,y)) {
        iphone1_camera_stop();
        if (app->machine.camera_sensor)
            s5l_mt9d112_clear_host_frame(app->machine.camera_sensor);
        app->camera_state = 0;
        snprintf(app->camera_message,sizeof app->camera_message,"Webcam disconnected.");
    }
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
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        snprintf(app->status, sizeof app->status, "SDL initialization failed: %s", SDL_GetError());
        return false;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    app->window = SDL_CreateWindow("iPhone OS 1.0 — Native iPhone", SDL_WINDOWPOS_CENTERED,
                                   SDL_WINDOWPOS_CENTERED, UI_WIDTH, UI_HEIGHT,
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
    (void)SDL_RenderSetLogicalSize(app->renderer, UI_WIDTH, UI_HEIGHT);
    (void)SDL_RenderSetIntegerScale(app->renderer, SDL_FALSE);
    app->screen = SDL_CreateTexture(app->renderer, SDL_PIXELFORMAT_RGB24,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    PHONE_WIDTH, PHONE_HEIGHT);
    app->camera_preview = SDL_CreateTexture(app->renderer, SDL_PIXELFORMAT_RGBA32,
                                            SDL_TEXTUREACCESS_STREAMING,
                                            CAMERA_WIDTH, CAMERA_HEIGHT);
    if (!app->camera_preview) {
        snprintf(app->camera_message,sizeof app->camera_message,
                 "Camera preview unavailable: %s",SDL_GetError());
    }
    if (!app->screen) {
        snprintf(app->status, sizeof app->status, "Could not allocate the guest display texture: %s",
                 SDL_GetError());
        return false;
    }
    return true;
}

static void start_audio(app_t *app) {
    SDL_AudioSpec wanted;
    memset(&wanted, 0, sizeof wanted);
    wanted.freq = (int)s5l8900_audio_rate(&app->machine);
    if (wanted.freq <= 0) wanted.freq = 44100;
    wanted.format = AUDIO_S16LSB;
    wanted.channels = 2u;
    wanted.samples = 1024u;
    app->audio = SDL_OpenAudioDevice(NULL,0,&wanted,NULL,0);
    if (app->audio) SDL_PauseAudioDevice(app->audio,0);
    else fprintf(stderr,"Audio output unavailable: %s\n",SDL_GetError());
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
    snprintf(app->storage_message,sizeof app->storage_message,
             "Ready. Drop an IPA here to install it into the phone.");
    snprintf(app->camera_message,sizeof app->camera_message,
             "Not connected. Press Connect to request camera permission.");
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
    app.camera_rgba = (uint8_t *)malloc(CAMERA_BYTES);
    if (!app.rgb || !app.camera_rgba ||
        !configure_paths(&app, resources) || !initialize_guest(&app)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "iPhone OS 1.0",
                                 app.rgb ? app.status : "Not enough memory for the guest display.",
                                 app.window);
        free(app.camera_rgba);
        free(app.rgb);
        SDL_Quit();
        return 1;
    }
    start_audio(&app);
    app.running = true;
    app.paused = false;
    SDL_EventState(SDL_DROPFILE,SDL_ENABLE);
    snprintf(app.status, sizeof app.status,
             "Ready. Touch the display, press the Home button, or use Storage and Camera.");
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
    iphone1_camera_stop();
    if (app.machine.camera_sensor) s5l_mt9d112_clear_host_frame(app.machine.camera_sensor);
    (void)save_checkpoint(&app);
    if (app.audio) SDL_CloseAudioDevice(app.audio);
    if (app.camera_preview) SDL_DestroyTexture(app.camera_preview);
    if (app.screen) SDL_DestroyTexture(app.screen);
    if (app.renderer) SDL_DestroyRenderer(app.renderer);
    if (app.window) SDL_DestroyWindow(app.window);
    if (app.machine_ready) s5l8900_free(&app.machine);
    free(app.camera_rgba);
    free(app.rgb);
    SDL_Quit();
    return 0;
}
