#include "iphone1_installer.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__

static bool join_path(char *out, size_t cap, const char *left, const char *right)
{
    int n = snprintf(out, cap, "%s%s%s", left,
                     left[0] && left[strlen(left)-1u] == '/' ? "" : "/", right);
    return n > 0 && (size_t)n < cap;
}

static bool run_command(char *const argv[], char *output, size_t capacity)
{
    int pipes[2], status = 0;
    pid_t child;
    size_t used = 0u;
    if (!argv || !argv[0] || pipe(pipes) != 0) return false;
    child = fork();
    if (child < 0) {
        close(pipes[0]); close(pipes[1]);
        return false;
    }
    if (child == 0) {
        close(pipes[0]);
        (void)dup2(pipes[1], STDOUT_FILENO);
        (void)dup2(pipes[1], STDERR_FILENO);
        close(pipes[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pipes[1]);
    if (output && capacity) output[0] = '\0';
    for (;;) {
        char buffer[1024];
        ssize_t n = read(pipes[0], buffer, sizeof buffer);
        if (n > 0) {
            if (output && capacity > 1u && used < capacity - 1u) {
                size_t copy = (size_t)n;
                if (copy > capacity - 1u - used) copy = capacity - 1u - used;
                memcpy(output + used, buffer, copy);
                used += copy;
                output[used] = '\0';
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        close(pipes[0]);
        (void)waitpid(child, &status, 0);
        return false;
    }
    close(pipes[0]);
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (!path || !*path || lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dir = opendir(path);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            char child[PATH_MAX];
            if (join_path(child, sizeof child, path, entry->d_name))
                remove_tree(child);
        }
        closedir(dir);
    }
    (void)rmdir(path);
}

static bool write_volume_copy(const uint8_t *ram, size_t ram_size,
                              const iphone1_guest_volume_t *volume,
                              const char *path)
{
    if (!ram || !volume || volume->offset > ram_size ||
        volume->size > ram_size - volume->offset) return false;
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    const uint8_t *source = ram + volume->offset;
    size_t remaining = volume->size;
    bool ok = true;
    while (remaining) {
        size_t n = remaining < 65536u ? remaining : 65536u;
        if (fwrite(source, 1u, n, file) != n) { ok = false; break; }
        source += n;
        remaining -= n;
    }
    if (fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (!ok) (void)remove(path);
    return ok;
}

static bool read_volume_copy(uint8_t *ram, size_t ram_size,
                             const iphone1_guest_volume_t *volume,
                             const char *path)
{
    struct stat st;
    if (!ram || !volume || volume->offset > ram_size ||
        volume->size > ram_size - volume->offset ||
        stat(path, &st) != 0 || st.st_size < 0 ||
        (uint64_t)st.st_size != (uint64_t)volume->size) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    void *mapped = mmap(NULL, volume->size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) return false;
    memcpy(ram + volume->offset, mapped, volume->size);
    munmap(mapped, volume->size);
    return true;
}


typedef struct {
    bool enabled;
    uint64_t info_offset;
    size_t info_size;
    uint64_t journal_offset;
    size_t journal_size;
    uint8_t *info_block;
    uint8_t *journal;
} guest_journal_backup_t;

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p)
{
    return ((uint64_t)read_be32(p) << 32) | read_be32(p + 4);
}

static bool file_read_at(FILE *file, uint64_t offset, void *data, size_t size)
{
    if (offset > (uint64_t)INT64_MAX ||
        fseeko(file, (off_t)offset, SEEK_SET) != 0) return false;
    return fread(data, 1u, size, file) == size;
}

static bool file_write_at(FILE *file, uint64_t offset,
                          const void *data, size_t size)
{
    if (offset > (uint64_t)INT64_MAX ||
        fseeko(file, (off_t)offset, SEEK_SET) != 0) return false;
    return fwrite(data, 1u, size, file) == size;
}

static void journal_backup_dispose(guest_journal_backup_t *backup)
{
    if (!backup) return;
    free(backup->info_block);
    free(backup->journal);
    memset(backup, 0, sizeof *backup);
}

/* hdiutil's HFS mount can rewrite the journal header for 512-byte host
 * sectors. iPhone OS 1 expects the original 2048-byte journal geometry, so
 * preserve the guest's clean journal and put it back after detaching. */
static bool journal_backup_capture(const char *image,
                                   guest_journal_backup_t *backup,
                                   char *error, size_t error_capacity)
{
    FILE *file = NULL;
    struct stat st;
    uint8_t volume_header[512], journal_header[32];
    uint32_t attributes, block_size, info_block_number;
    uint64_t image_size;
    bool ok = false;

    memset(backup, 0, sizeof *backup);
    file = fopen(image, "rb");
    if (!file || fstat(fileno(file), &st) != 0 || st.st_size < 0) {
        snprintf(error, error_capacity, "Could not inspect the guest HFS journal: %s",
                 strerror(errno));
        goto done;
    }
    image_size = (uint64_t)st.st_size;
    if (image_size < 1536u || !file_read_at(file, 1024u,
                                            volume_header, sizeof volume_header)) {
        snprintf(error, error_capacity, "The guest HFS volume header is incomplete.");
        goto done;
    }
    attributes = read_be32(volume_header + 4u);
    if (!(attributes & 0x00002000u)) {
        ok = true;
        goto done;
    }

    block_size = read_be32(volume_header + 40u);
    info_block_number = read_be32(volume_header + 12u);
    if (block_size < 512u || block_size > 1024u * 1024u) {
        snprintf(error, error_capacity, "The guest HFS journal has an invalid allocation-block size.");
        goto done;
    }
    backup->info_offset = (uint64_t)info_block_number * block_size;
    backup->info_size = block_size;
    if (backup->info_offset > image_size ||
        backup->info_size > image_size - backup->info_offset) {
        snprintf(error, error_capacity, "The guest HFS journal-info block is outside the volume.");
        goto done;
    }
    backup->info_block = (uint8_t *)malloc(backup->info_size);
    if (!backup->info_block ||
        !file_read_at(file, backup->info_offset, backup->info_block,
                      backup->info_size)) {
        snprintf(error, error_capacity, "Could not read the guest HFS journal-info block.");
        goto done;
    }

    backup->journal_offset = read_be64(backup->info_block + 36u);
    uint64_t journal_size = read_be64(backup->info_block + 44u);
    if (journal_size < sizeof journal_header ||
        journal_size > 256u * 1024u * 1024u ||
        journal_size > (uint64_t)SIZE_MAX ||
        backup->journal_offset > image_size ||
        journal_size > image_size - backup->journal_offset) {
        snprintf(error, error_capacity, "The guest HFS journal has invalid bounds or size.");
        goto done;
    }
    backup->journal_size = (size_t)journal_size;
    if (!file_read_at(file, backup->journal_offset,
                      journal_header, sizeof journal_header)) {
        snprintf(error, error_capacity, "Could not read the guest HFS journal header.");
        goto done;
    }
    if (!(read_be32(backup->info_block) & 4u) &&
        read_be64(journal_header + 8u) != read_be64(journal_header + 16u)) {
        snprintf(error, error_capacity,
                 "The iPhone filesystem journal is busy. Let the phone finish its disk activity and retry.");
        goto done;
    }

    backup->journal = (uint8_t *)malloc(backup->journal_size);
    if (!backup->journal ||
        !file_read_at(file, backup->journal_offset, backup->journal,
                      backup->journal_size)) {
        snprintf(error, error_capacity, "Could not preserve the guest HFS journal.");
        goto done;
    }
    backup->enabled = true;
    ok = true;

done:
    if (file) fclose(file);
    if (!ok) journal_backup_dispose(backup);
    return ok;
}

static bool journal_backup_restore(const char *image,
                                   const guest_journal_backup_t *backup,
                                   char *error, size_t error_capacity)
{
    if (!backup || !backup->enabled) return true;
    FILE *file = fopen(image, "r+b");
    if (!file) {
        snprintf(error, error_capacity, "Could not reopen the guest image to restore its journal: %s",
                 strerror(errno));
        return false;
    }
    bool ok = file_write_at(file, backup->info_offset,
                            backup->info_block, backup->info_size) &&
              file_write_at(file, backup->journal_offset,
                            backup->journal, backup->journal_size) &&
              fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0) ok = false;
    if (!ok)
        snprintf(error, error_capacity, "Could not restore the original iPhone HFS journal.");
    return ok;
}

static bool mark_bundle_executable(const char *app_path,
                                   char *error, size_t error_capacity)
{
    char info[PATH_MAX], command_output[256], executable[PATH_MAX];
    struct stat st;
    if (!join_path(info, sizeof info, app_path, "Info.plist")) {
        snprintf(error, error_capacity, "App Info.plist path is too long.");
        return false;
    }
    char *const plist_args[] = {
        "/usr/libexec/PlistBuddy", "-c", "Print :CFBundleExecutable", info, NULL
    };
    if (!run_command(plist_args, command_output, sizeof command_output)) {
        snprintf(error, error_capacity, "The app's Info.plist has no readable CFBundleExecutable.");
        return false;
    }
    command_output[strcspn(command_output, "\r\n")] = '\0';
    if (!command_output[0] || strchr(command_output, '/') ||
        strchr(command_output, '\\') || !strcmp(command_output, ".") ||
        !strcmp(command_output, "..") ||
        !join_path(executable, sizeof executable, app_path, command_output) ||
        stat(executable, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(error, error_capacity, "The app's CFBundleExecutable is missing or invalid.");
        return false;
    }
    if (chmod(executable, 0755) != 0) {
        snprintf(error, error_capacity, "Could not mark the guest app executable: %s",
                 strerror(errno));
        return false;
    }
    return true;
}


static bool ends_with_app(const char *name)
{
    size_t n = strlen(name);
    return n > 4u && strcasecmp(name + n - 4u, ".app") == 0;
}

static bool valid_app_bundle(const char *path)
{
    char info[PATH_MAX];
    struct stat st;
    return join_path(info, sizeof info, path, "Info.plist") &&
           stat(info, &st) == 0 && S_ISREG(st.st_mode);
}

static bool copy_app_bundle(const char *source, const char *destination,
                            char *error, size_t error_capacity)
{
    char backup[PATH_MAX], output[1024];
    struct stat st;
    bool had_old = lstat(destination, &st) == 0;
    if (had_old) {
        int n = snprintf(backup, sizeof backup, "%s.iphone1-backup", destination);
        if (n < 0 || (size_t)n >= sizeof backup || lstat(backup, &st) == 0) {
            snprintf(error, error_capacity, "An upgrade backup already exists for this app.");
            return false;
        }
        if (rename(destination, backup) != 0) {
            snprintf(error, error_capacity, "Could not protect the installed app before updating: %s",
                     strerror(errno));
            return false;
        }
    }
    char *const args[] = {"/usr/bin/ditto", "--norsrc", "--noextattr",
                          (char *)source, (char *)destination, NULL};
    if (!run_command(args, output, sizeof output)) {
        remove_tree(destination);
        if (had_old) (void)rename(backup, destination);
        snprintf(error, error_capacity, "Copying the app bundle failed: %.140s",
                 output[0] ? output : "ditto returned an error");
        return false;
    }
    if (had_old) remove_tree(backup);
    return true;
}

bool iphone1_installer_install_ipa(const char *ipa_path,
                                   uint8_t *guest_ram, size_t guest_ram_size,
                                   const iphone1_guest_volume_t *volume,
                                   char *bundle_name, size_t bundle_capacity,
                                   char *message, size_t message_capacity)
{
    char temp_template[] = "/tmp/iphone1-install-XXXXXX";
    char *temp_dir = NULL;
    char image[PATH_MAX], extract[PATH_MAX], payload[PATH_MAX], mount[PATH_MAX];
    char output[2048], app_source[PATH_MAX], mounted_apps[PATH_MAX];
    char app_name[NAME_MAX + 1u], installed_app[PATH_MAX];
    guest_journal_backup_t journal_backup;
    char *selected = NULL;
    unsigned app_count = 0u;
    bool attached = false, success = false;
    memset(&journal_backup, 0, sizeof journal_backup);

    if (message && message_capacity) message[0] = '\0';
    if (bundle_name && bundle_capacity) bundle_name[0] = '\0';
    if (!ipa_path || !*ipa_path || !guest_ram || !volume ||
        !message || !message_capacity || !bundle_name || !bundle_capacity) {
        if (message && message_capacity)
            snprintf(message, message_capacity, "Installer received invalid input.");
        return false;
    }
    if (volume->offset > guest_ram_size ||
        volume->size > guest_ram_size - volume->offset) {
        snprintf(message, message_capacity, "Guest HFSX volume is outside guest RAM.");
        return false;
    }
    struct stat ipa_stat;
    if (stat(ipa_path, &ipa_stat) != 0 || !S_ISREG(ipa_stat.st_mode)) {
        snprintf(message, message_capacity, "Could not read the selected IPA: %s",
                 strerror(errno));
        return false;
    }

    temp_dir = mkdtemp(temp_template);
    if (!temp_dir) {
        snprintf(message, message_capacity, "Could not create the installer workspace: %s",
                 strerror(errno));
        return false;
    }
    if (!join_path(image,sizeof image,temp_dir,"GuestRootFS.img") ||
        !join_path(extract,sizeof extract,temp_dir,"Extracted") ||
        !join_path(payload,sizeof payload,extract,"Payload") ||
        !join_path(mount,sizeof mount,temp_dir,"MountedRoot")) {
        snprintf(message,message_capacity,"Installer workspace path is too long.");
        goto done;
    }
    if (mkdir(extract,0700) != 0 || mkdir(mount,0700) != 0 ||
        !write_volume_copy(guest_ram,guest_ram_size,volume,image)) {
        snprintf(message,message_capacity,"Could not prepare a safe guest filesystem copy: %s",
                 strerror(errno));
        goto done;
    }

    char *const unpack_args[] = {"/usr/bin/ditto","-x","-k",
                                 (char *)ipa_path,extract,NULL};
    if (!run_command(unpack_args,output,sizeof output)) {
        snprintf(message,message_capacity,"IPA extraction failed: %.150s",
                 output[0] ? output : "invalid ZIP archive");
        goto done;
    }

    DIR *dir = opendir(payload);
    if (!dir) {
        snprintf(message,message_capacity,"This IPA has no Payload directory.");
        goto done;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!ends_with_app(entry->d_name)) continue;
        if (!strcmp(entry->d_name, ".app") ||
            strchr(entry->d_name, '/') || strchr(entry->d_name, '\\')) continue;
        if (!join_path(app_source,sizeof app_source,payload,entry->d_name)) continue;
        struct stat st;
        if (lstat(app_source,&st) != 0 || !S_ISDIR(st.st_mode) ||
            !valid_app_bundle(app_source)) continue;
        app_count++;
        if (app_count == 1u) {
            selected = strdup(app_source);
            snprintf(app_name,sizeof app_name,"%s",entry->d_name);
        }
    }
    closedir(dir);
    if (app_count != 1u || !selected) {
        snprintf(message,message_capacity,
                 app_count ? "This IPA contains multiple app bundles; use one app per IPA."
                           : "This IPA contains no valid Payload/*.app bundle.");
        goto done;
    }

    if (!journal_backup_capture(image, &journal_backup, message, message_capacity))
        goto done;

    char *const attach_args[] = {"/usr/bin/hdiutil","attach",
                                 "-imagekey","diskimage-class=CRawDiskImage",
                                 "-nobrowse","-noverify","-owners","off",
                                 "-mountpoint",mount,image,NULL};
    if (!run_command(attach_args,output,sizeof output)) {
        snprintf(message,message_capacity,"Could not mount the guest HFSX volume: %.145s",
                 output[0] ? output : "hdiutil attach failed");
        goto done;
    }
    attached = true;
    if (!join_path(mounted_apps,sizeof mounted_apps,mount,"Applications") ||
        !join_path(installed_app,sizeof installed_app,mounted_apps,app_name)) {
        snprintf(message,message_capacity,"Mounted Applications path is too long.");
        goto done;
    }
    struct stat applications;
    if (stat(mounted_apps,&applications) != 0 || !S_ISDIR(applications.st_mode)) {
        snprintf(message,message_capacity,"The guest volume has no /Applications directory.");
        goto done;
    }
    if (!copy_app_bundle(selected,installed_app,output,sizeof output)) {
        snprintf(message,message_capacity,"Could not install the app into /Applications: %.140s",output);
        goto done;
    }
    if (!mark_bundle_executable(installed_app, message, message_capacity))
        goto done;

    char *const clean_args[] = {"/usr/sbin/dot_clean","-m",mounted_apps,NULL};
    if (!run_command(clean_args,output,sizeof output)) {
        snprintf(message,message_capacity,"Could not remove macOS metadata from the app bundle: %.120s",
                 output[0] ? output : "dot_clean failed");
        goto done;
    }
    static const char *host_junk[] = {
        ".fseventsd", ".Spotlight-V100", ".Trashes",
        ".TemporaryItems", ".DS_Store"
    };
    for (size_t i = 0; i < sizeof host_junk / sizeof host_junk[0]; i++) {
        char junk_path[PATH_MAX];
        if (!join_path(junk_path,sizeof junk_path,mount,host_junk[i])) {
            snprintf(message,message_capacity,"Guest filesystem cleanup path is too long.");
            goto done;
        }
        remove_tree(junk_path);
    }
    snprintf(bundle_name,bundle_capacity,"%s",app_name);

    char *const detach_args[] = {"/usr/bin/hdiutil","detach",mount,NULL};
    if (!run_command(detach_args,output,sizeof output)) {
        snprintf(message,message_capacity,"The guest filesystem could not be cleanly unmounted: %.140s",
                 output[0] ? output : "hdiutil detach failed");
        goto done;
    }
    attached = false;
    if (!journal_backup_restore(image, &journal_backup, message, message_capacity))
        goto done;
    if (!read_volume_copy(guest_ram,guest_ram_size,volume,image)) {
        snprintf(message,message_capacity,"The installed image could not be copied back into guest RAM.");
        goto done;
    }
    snprintf(message,message_capacity,"Installed %s into the guest /Applications folder.",app_name);
    success = true;

done:
    if (attached) {
        char *const detach_force[] = {"/usr/bin/hdiutil","detach","-force",mount,NULL};
        (void)run_command(detach_force,output,sizeof output);
    }
    journal_backup_dispose(&journal_backup);
    free(selected);
    if (temp_dir) remove_tree(temp_dir);
    return success;
}

#else

bool iphone1_installer_install_ipa(const char *ipa_path,
                                   uint8_t *guest_ram, size_t guest_ram_size,
                                   const iphone1_guest_volume_t *volume,
                                   char *bundle_name, size_t bundle_capacity,
                                   char *message, size_t message_capacity)
{
    (void)ipa_path; (void)guest_ram; (void)guest_ram_size; (void)volume;
    (void)bundle_name; (void)bundle_capacity;
    if (message && message_capacity)
        snprintf(message,message_capacity,"IPA installation is available in the native macOS app.");
    return false;
}

#endif
