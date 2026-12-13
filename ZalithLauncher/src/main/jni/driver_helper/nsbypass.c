//
// Created by maks on 05.06.2023.
// Modifiled by Vera-Firefly on 17.01.2025.
//
#include "nsbypass.h"
#include <dlfcn.h>
#include <android/dlext.h>
#include <android/log.h>
#include <sys/mman.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <linux/limits.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <elf.h>
#include <errno.h>
#include <stdarg.h>

#define OP_MS 0b11111100000000000000000000000000
#define BL_OP 0b10010100000000000000000000000000
#define BL_IM 0b00000011111111111111111111111111
#define SEARCH_PATH "/system/lib64"

typedef void* (*loader_dlopen_t)(const char* filename, int flags, const void* caller_addr);
typedef struct android_namespace_t* (*ld_android_create_namespace_t)(
    const char* name, const char* ld_library_path, const char* default_library_path, uint64_t type,
    const char* permitted_when_isolated_path, struct android_namespace_t* parent, const void* caller_addr);
typedef bool (*ld_android_link_namespaces_t)(struct android_namespace_t* namespace_from,
                                              struct android_namespace_t* namespace_to,
                                              const char* shared_libs_sonames);
typedef struct android_namespace_t* (*ld_android_get_exported_namespace_t)(const char* name);

static ld_android_create_namespace_t android_create_namespace = NULL;
static struct android_namespace_t* driver_namespace = NULL;
static char g_linker_error[512];

static void set_linker_error(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_linker_error, sizeof(g_linker_error), fmt, args);
    va_end(args);
}

const char* linker_ns_last_error(void) {
    return g_linker_error;
}

bool patch_elf_soname(int patchfd, int realfd, uint16_t patchid);

static struct android_namespace_t* create_namespace_local(
    const char* name, const char* ld_library_path, const char* default_library_path, uint64_t type,
    const char* permitted_when_isolated_path, struct android_namespace_t* parent) {
    void* caller = __builtin_return_address(0);
    return android_create_namespace(name, ld_library_path, default_library_path, type,
                                     permitted_when_isolated_path, parent, caller);
}

static void* find_branch_label(void* func_start) {
    void* func_page_start = (void*)(((uintptr_t)func_start) & ~(PAGE_SIZE - 1));
    mprotect(func_page_start, PAGE_SIZE, PROT_READ | PROT_EXEC);
    uint32_t* bl_addr = func_start;

    while ((*bl_addr & OP_MS) != BL_OP) {
        bl_addr++;
    }
    return ((char*)bl_addr) + (*bl_addr & BL_IM) * 4;
}

bool linker_ns_load(const char* lib_search_path) {
#ifdef CUSTOM_VKDRIVER_POSSIBLE
    g_linker_error[0] = '\0';
    if (!lib_search_path || !*lib_search_path) {
        set_linker_error("custom driver native-library path is empty");
        return false;
    }

    loader_dlopen_t loader_dlopen = find_branch_label(&dlopen);
    mprotect(loader_dlopen, PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);

    void* ld_android_handle = loader_dlopen("ld-android.so", RTLD_LAZY, &dlopen);
    if (!ld_android_handle) {
        const char* error = dlerror();
        set_linker_error("cannot open ld-android.so: %s", error ? error : "unknown linker error");
        return false;
    }

    android_create_namespace = dlsym(ld_android_handle, "__loader_android_create_namespace");
    ld_android_link_namespaces_t android_link_namespaces =
        (ld_android_link_namespaces_t)dlsym(ld_android_handle, "__loader_android_link_namespaces");
    if (!android_create_namespace || !android_link_namespaces) {
        set_linker_error("Android linker namespace symbols are unavailable");
        dlclose(ld_android_handle);
        return false;
    }

    /*
     * Android keeps vendor graphics HAL dependencies in the SP-HAL namespace.
     * Include the standard vendor library directories as a fallback for devices
     * whose linker configuration exposes those paths to isolated app namespaces.
     */
    static const char* vendor_paths =
        "/vendor/lib64:/odm/lib64:"
        "/vendor/lib64/egl:/vendor/lib64/hw:"
        "/odm/lib64/egl:/odm/lib64/hw";
    size_t full_path_size = strlen(SEARCH_PATH) + strlen(lib_search_path) +
                            strlen(vendor_paths) + 3;
    char* full_path = (char*)malloc(full_path_size);
    if (!full_path) {
        set_linker_error("out of memory creating driver namespace path");
        dlclose(ld_android_handle);
        return false;
    }
    snprintf(full_path, full_path_size, "%s:%s:%s", SEARCH_PATH,
             lib_search_path, vendor_paths);

    driver_namespace = create_namespace_local("driver_namespace", full_path, full_path, 3,
                                               "/system/:/data/:/vendor/:/odm/:/apex/:/system_ext", NULL);
    free(full_path);
    if (!driver_namespace) {
        set_linker_error("Android linker refused to create the isolated driver namespace");
        dlclose(ld_android_handle);
        return false;
    }

    // These links expose only the Android linker/native-loader interfaces needed by the driver.
    android_link_namespaces(driver_namespace, NULL, "ld-android.so");
    android_link_namespaces(driver_namespace, NULL, "libnativeloader.so");
    android_link_namespaces(driver_namespace, NULL, "libnativeloader_lazy.so");

    /*
     * libvulkan.so on some OEM builds has a DT_NEEDED dependency on a private
     * vendor GPU library (Samsung's build reports libgpud_sys.so). That library
     * belongs to Android's sphal namespace, not the app's default namespace.
     * Link this exact SONAME to sphal so its own transitive dependencies remain
     * resolved by the platform's vendor linker configuration.
     */
    void* dl_android_handle = loader_dlopen("libdl_android.so", RTLD_NOW, &dlopen);
    if (dl_android_handle) {
        ld_android_get_exported_namespace_t get_exported_namespace =
            (ld_android_get_exported_namespace_t)dlsym(
                dl_android_handle, "android_get_exported_namespace");
        if (get_exported_namespace) {
            struct android_namespace_t* sphal_namespace = get_exported_namespace("sphal");
            if (sphal_namespace) {
                if (!android_link_namespaces(driver_namespace, sphal_namespace,
                                             "libgpud_sys.so")) {
                    const char* error = dlerror();
                    __android_log_print(ANDROID_LOG_WARN, "DriverSupp",
                        "Could not link libgpud_sys.so to sphal namespace: %s",
                        error ? error : "linker rejected namespace link");
                } else {
                    __android_log_print(ANDROID_LOG_INFO, "DriverSupp",
                        "Linked vendor GPU dependency libgpud_sys.so through sphal");
                }
            } else {
                __android_log_print(ANDROID_LOG_WARN, "DriverSupp",
                    "The Android sphal namespace is not exported; using vendor search paths");
            }
        } else {
            __android_log_print(ANDROID_LOG_WARN, "DriverSupp",
                "android_get_exported_namespace is unavailable; using vendor search paths");
        }
        dlclose(dl_android_handle);
    } else {
        __android_log_print(ANDROID_LOG_WARN, "DriverSupp",
            "libdl_android.so unavailable while preparing vendor GPU namespace link");
    }

    dlclose(ld_android_handle);
    return true;
#else
    set_linker_error("custom Vulkan drivers are not enabled in this build");
    return false;
#endif
}

void* linker_ns_dlopen(const char* name, int flag) {
#ifdef CUSTOM_VKDRIVER_POSSIBLE
    if (!driver_namespace) {
        set_linker_error("driver namespace has not been initialized");
        return NULL;
    }
    android_dlextinfo dlextinfo = {
        .flags = ANDROID_DLEXT_USE_NAMESPACE,
        .library_namespace = driver_namespace
    };
    dlerror();
    void* handle = android_dlopen_ext(name, flag, &dlextinfo);
    if (!handle) {
        const char* error = dlerror();
        set_linker_error("cannot load %s in driver namespace: %s",
                         name ? name : "(null)", error ? error : "no linker detail");
    }
    return handle;
#else
    return NULL;
#endif
}

void* linker_ns_dlopen_unique(const char* tmpdir, const char* name, int flags) {
#ifdef CUSTOM_VKDRIVER_POSSIBLE
    char system_path[PATH_MAX];
    char temp_path[PATH_MAX];
    static uint16_t patch_id = 1;
    int patch_fd = -1;
    int real_fd = -1;

    if (!driver_namespace) {
        set_linker_error("driver namespace has not been initialized");
        return NULL;
    }
    if (!tmpdir || !*tmpdir) {
        set_linker_error("temporary cache directory is empty");
        return NULL;
    }
    if (!name || !*name) {
        set_linker_error("system library name is empty");
        return NULL;
    }

    int path_len = snprintf(temp_path, sizeof(temp_path), "%s/vulkan-loader-XXXXXX", tmpdir);
    if (path_len < 0 || (size_t)path_len >= sizeof(temp_path)) {
        set_linker_error("temporary loader path is too long");
        return NULL;
    }
    patch_fd = mkstemp(temp_path);
    if (patch_fd < 0) {
        int saved_errno = errno;
        set_linker_error("cannot create temporary loader in %s: errno=%d (%s)",
                         tmpdir, saved_errno, strerror(saved_errno));
        return NULL;
    }
    fchmod(patch_fd, S_IRUSR | S_IWUSR);
    fcntl(patch_fd, F_SETFD, FD_CLOEXEC);

    path_len = snprintf(system_path, sizeof(system_path), "%s/%s", SEARCH_PATH, name);
    if (path_len < 0 || (size_t)path_len >= sizeof(system_path)) {
        set_linker_error("system loader path is too long");
        close(patch_fd);
        unlink(temp_path);
        return NULL;
    }

    real_fd = open(system_path, O_RDONLY | O_CLOEXEC);
    if (real_fd < 0) {
        int saved_errno = errno;
        set_linker_error("cannot open %s: errno=%d (%s)", system_path,
                         saved_errno, strerror(saved_errno));
        close(patch_fd);
        unlink(temp_path);
        return NULL;
    }

    uint16_t this_patch_id = patch_id;
    patch_id = (uint16_t)((patch_id + 1) & 0x0fff);
    if (patch_id == 0) patch_id = 1;

    if (!patch_elf_soname(patch_fd, real_fd, this_patch_id)) {
        int saved_errno = errno;
        set_linker_error("cannot prepare a private copy of %s (errno=%d: %s)",
                         name, saved_errno, strerror(saved_errno));
        close(real_fd);
        close(patch_fd);
        unlink(temp_path);
        return NULL;
    }
    close(real_fd);

    char proc_path[64];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", patch_fd);
    android_dlextinfo extinfo = {
        .flags = ANDROID_DLEXT_USE_NAMESPACE | ANDROID_DLEXT_USE_LIBRARY_FD,
        .library_fd = patch_fd,
        .library_namespace = driver_namespace
    };

    dlerror();
    void* handle = android_dlopen_ext(proc_path, flags, &extinfo);
    if (!handle) {
        const char* error = dlerror();
        set_linker_error("android_dlopen_ext(%s) failed: %s",
                         system_path, error ? error : "no linker detail");
        __android_log_print(ANDROID_LOG_ERROR, "DriverSupp",
                            "PanVK loader: %s", g_linker_error);
    } else {
        set_linker_error("loaded %s through isolated namespace", name);
        __android_log_print(ANDROID_LOG_INFO, "DriverSupp",
                            "PanVK loader: successfully loaded %s", name);
    }

    close(patch_fd);
    unlink(temp_path);
    return handle;
#else
    return NULL;
#endif
}

/*
 * Patch DT_SONAME through the ELF program headers, not section headers.
 * Android system libraries are allowed to be stripped of their section
 * header table; PT_DYNAMIC and PT_LOAD remain part of the runtime ELF ABI.
 */
bool patch_elf_soname(int patchfd, int realfd, uint16_t patchid) {
    struct stat realstat;
    if (fstat(realfd, &realstat) != 0)
        return false;
    if (realstat.st_size < (off_t)sizeof(Elf64_Ehdr) ||
        (uintmax_t)realstat.st_size > (uintmax_t)SIZE_MAX) {
        errno = ENOEXEC;
        return false;
    }

    size_t file_size = (size_t)realstat.st_size;
    if (ftruncate(patchfd, realstat.st_size) != 0)
        return false;

    char* target = (char*)mmap(NULL, file_size, PROT_READ | PROT_WRITE, MAP_SHARED, patchfd, 0);
    if (target == MAP_FAILED)
        return false;

    size_t copied = 0;
    while (copied < file_size) {
        ssize_t count = pread(realfd, target + copied, file_size - copied, (off_t)copied);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (count == 0) errno = EIO;
            munmap(target, file_size);
            return false;
        }
        copied += (size_t)count;
    }

    Elf64_Ehdr* ehdr = (Elf64_Ehdr*)target;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
        ehdr->e_machine != EM_AARCH64 ||
        ehdr->e_phentsize != sizeof(Elf64_Phdr) ||
        ehdr->e_phnum == 0 ||
        ehdr->e_phoff > file_size ||
        (uint64_t)ehdr->e_phnum * sizeof(Elf64_Phdr) > file_size - ehdr->e_phoff) {
        errno = ENOEXEC;
        munmap(target, file_size);
        return false;
    }

    Elf64_Phdr* phdrs = (Elf64_Phdr*)(target + ehdr->e_phoff);
    Elf64_Phdr* dynamic_phdr = NULL;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        Elf64_Phdr* phdr = &phdrs[i];
        if (phdr->p_offset > file_size || phdr->p_filesz > file_size - phdr->p_offset) {
            errno = ENOEXEC;
            munmap(target, file_size);
            return false;
        }
        if (phdr->p_type == PT_DYNAMIC)
            dynamic_phdr = phdr;
    }
    if (!dynamic_phdr || dynamic_phdr->p_filesz < sizeof(Elf64_Dyn) ||
        dynamic_phdr->p_filesz % sizeof(Elf64_Dyn) != 0) {
        errno = ENOEXEC;
        munmap(target, file_size);
        return false;
    }

    uint64_t strtab_vaddr = 0;
    uint64_t strtab_size = 0;
    uint64_t soname_offset = UINT64_MAX;
    Elf64_Dyn* entries = (Elf64_Dyn*)(target + dynamic_phdr->p_offset);
    size_t entry_count = dynamic_phdr->p_filesz / sizeof(Elf64_Dyn);
    for (size_t i = 0; i < entry_count; i++) {
        if (entries[i].d_tag == DT_NULL)
            break;
        if (entries[i].d_tag == DT_STRTAB)
            strtab_vaddr = entries[i].d_un.d_ptr;
        else if (entries[i].d_tag == DT_STRSZ)
            strtab_size = entries[i].d_un.d_val;
        else if (entries[i].d_tag == DT_SONAME)
            soname_offset = entries[i].d_un.d_val;
    }

    if (!strtab_vaddr || !strtab_size || soname_offset == UINT64_MAX ||
        soname_offset > strtab_size || strtab_size - soname_offset < 4) {
        errno = ENOEXEC;
        munmap(target, file_size);
        return false;
    }

    uint64_t strtab_file_offset = UINT64_MAX;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        Elf64_Phdr* phdr = &phdrs[i];
        if (phdr->p_type == PT_LOAD && strtab_vaddr >= phdr->p_vaddr &&
            strtab_vaddr - phdr->p_vaddr < phdr->p_filesz) {
            strtab_file_offset = phdr->p_offset + (strtab_vaddr - phdr->p_vaddr);
            break;
        }
    }

    if (strtab_file_offset == UINT64_MAX ||
        strtab_file_offset > file_size ||
        strtab_size > file_size - strtab_file_offset ||
        soname_offset > strtab_size - 4) {
        errno = ENOEXEC;
        munmap(target, file_size);
        return false;
    }

    char* soname = target + strtab_file_offset + soname_offset;
    if (!memchr(soname, '\0', (size_t)(strtab_size - soname_offset)) ||
        strlen(soname) < 3) {
        errno = ENOEXEC;
        munmap(target, file_size);
        return false;
    }

    char replacement[4];
    snprintf(replacement, sizeof(replacement), "%03x", patchid & 0x0fff);
    memcpy(soname, replacement, 3);

    bool synced = msync(target, file_size, MS_SYNC) == 0;
    int saved_errno = errno;
    munmap(target, file_size);
    if (!synced) {
        errno = saved_errno;
        return false;
    }
    return true;
}
