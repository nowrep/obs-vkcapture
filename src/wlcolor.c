/*
OBS Linux Vulkan/OpenGL game capture
Copyright (C) 2026 SwiperN0Swiping <30219929+SwiperN0Swiping@users.noreply.github.com>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#define _GNU_SOURCE
#include "wlcolor.h"
#include "elfhacks.h"
#include "utils.h"
#include "color_management_v1.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__x86_64__)
#define R_GLOB_DAT R_X86_64_GLOB_DAT
#define R_JUMP_SLOT R_X86_64_JUMP_SLOT
#elif defined(__i386__)
#define R_GLOB_DAT R_386_GLOB_DAT
#define R_JUMP_SLOT R_386_JMP_SLOT
#elif defined(__aarch64__)
#define R_GLOB_DAT R_AARCH64_GLOB_DAT
#define R_JUMP_SLOT R_AARCH64_JUMP_SLOT
#endif

#ifdef __elf64
typedef ElfW(Rela) reloc_t;
#define DT_RELOC DT_RELA
#define DT_RELOCSZ DT_RELASZ
#define RELOC_TYPE ELF64_R_TYPE
#else
typedef ElfW(Rel) reloc_t;
#define DT_RELOC DT_REL
#define DT_RELOCSZ DT_RELSZ
#define RELOC_TYPE ELF32_R_TYPE
#endif

#define WL_CLOSURE_MAX_ARGS 20
#define NOT_DECLARED VK_COLOR_SPACE_MAX_ENUM_KHR

enum cm_kind { CM_CREATOR = 1, CM_DESCRIPTION, CM_SURFACE };

struct cm_obj {
    uint32_t id;
    enum cm_kind kind;
    VkColorSpaceKHR color_space;
    uint32_t surface_id;
    uint32_t primaries, tf;
    bool luminances;
};

static pthread_mutex_t table_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct cm_obj *objs;
static size_t obj_count, obj_cap;
static uint32_t generation;

static pthread_mutex_t install_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool watching;

static struct wl_proxy *(*real_marshal_array_flags)(struct wl_proxy *, uint32_t,
        const struct wl_interface *, uint32_t, uint32_t, union wl_argument *);
static void *real_marshal_flags;
static uint32_t (*real_get_id)(struct wl_proxy *);

static struct cm_obj *find_obj(uint32_t id, enum cm_kind kind)
{
    for (size_t i = 0; i < obj_count; i++) {
        if (objs[i].id == id) {
            return objs[i].kind == kind ? &objs[i] : NULL;
        }
    }
    return NULL;
}

static void remove_obj(struct cm_obj *o)
{
    if (o->kind == CM_SURFACE) {
        __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
    }
    *o = objs[--obj_count];
}

static void add_obj(struct cm_obj *o)
{
    for (size_t i = 0; i < obj_count; i++) {
        if (objs[i].id == o->id) {
            remove_obj(&objs[i]);
            break;
        }
    }
    if (obj_count == obj_cap) {
        size_t cap = obj_cap ? obj_cap * 2 : 16;
        struct cm_obj *n = realloc(objs, cap * sizeof(*objs));
        if (!n) {
            return;
        }
        objs = n;
        obj_cap = cap;
    }
    objs[obj_count++] = *o;
}

static void set_color_space(struct cm_obj *surface, VkColorSpaceKHR color_space)
{
    surface->color_space = color_space;
    __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
}

static VkColorSpaceKHR map_params(const struct cm_obj *c)
{
    if (c->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020 &&
            c->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) {
        return VK_COLOR_SPACE_HDR10_ST2084_EXT;
    }
    if (c->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_SRGB &&
            c->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR && !c->luminances) {
        return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    }
    return NOT_DECLARED;
}

static uint32_t object_id(const void *proxy)
{
    return proxy ? real_get_id((struct wl_proxy *)proxy) : 0;
}

static const struct wl_interface *proxy_interface(struct wl_proxy *proxy)
{
    return *(const struct wl_interface **)proxy; // struct wl_object comes first
}

static bool record_request(struct wl_proxy *proxy, uint32_t opcode,
        const union wl_argument *args, struct cm_obj *created)
{
    const char *name = proxy_interface(proxy)->name;
    bool is_surface_destroy = opcode == WL_SURFACE_DESTROY && !strcmp(name, "wl_surface");
    if (strncmp(name, "wp_", 3) && !is_surface_destroy) {
        return false;
    }

    uint32_t id = object_id(proxy);
    struct cm_obj *o;

    pthread_mutex_lock(&table_mutex);
    if (is_surface_destroy) {
        for (size_t i = 0; i < obj_count; i++) {
            if (objs[i].kind == CM_SURFACE && objs[i].surface_id == id) {
                objs[i].surface_id = 0;
                set_color_space(&objs[i], NOT_DECLARED);
            }
        }
    } else if (!strcmp(name, "wp_color_manager_v1")) {
        created->color_space = NOT_DECLARED;
        switch (opcode) {
        case WP_COLOR_MANAGER_V1_GET_SURFACE:
            created->kind = CM_SURFACE;
            created->surface_id = object_id(args[1].o);
            break;
        case WP_COLOR_MANAGER_V1_CREATE_PARAMETRIC_CREATOR:
            created->kind = CM_CREATOR;
            break;
        case WP_COLOR_MANAGER_V1_CREATE_WINDOWS_SCRGB:
            created->kind = CM_DESCRIPTION;
            created->color_space = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
            break;
        case WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100:
            created->kind = CM_DESCRIPTION;
            created->color_space = VK_COLOR_SPACE_HDR10_ST2084_EXT;
            break;
        }
    } else if (!strcmp(name, "wp_image_description_creator_params_v1") &&
            (o = find_obj(id, CM_CREATOR))) {
        switch (opcode) {
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_CREATE:
            created->kind = CM_DESCRIPTION;
            created->color_space = map_params(o);
            remove_obj(o);
            break;
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_SET_TF_NAMED:
            o->tf = args[0].u;
            break;
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_SET_TF_POWER:
            o->tf = 0;
            break;
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_SET_PRIMARIES_NAMED:
            o->primaries = args[0].u;
            break;
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_SET_PRIMARIES:
            o->primaries = 0;
            break;
        case WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_SET_LUMINANCES:
            o->luminances = true;
            break;
        }
    } else if (!strcmp(name, "wp_color_management_surface_v1") &&
            (o = find_obj(id, CM_SURFACE))) {
        switch (opcode) {
        case WP_COLOR_MANAGEMENT_SURFACE_V1_DESTROY:
            remove_obj(o);
            break;
        case WP_COLOR_MANAGEMENT_SURFACE_V1_SET_IMAGE_DESCRIPTION: {
            // applies at the next wl_surface.commit, counted now: at most one frame early
            struct cm_obj *desc = find_obj(object_id(args[0].o), CM_DESCRIPTION);
            set_color_space(o, desc ? desc->color_space : NOT_DECLARED);
            break;
        }
        case WP_COLOR_MANAGEMENT_SURFACE_V1_UNSET_IMAGE_DESCRIPTION:
            set_color_space(o, NOT_DECLARED);
            break;
        }
    } else if (!strcmp(name, "wp_image_description_v1") &&
            opcode == WP_IMAGE_DESCRIPTION_V1_DESTROY &&
            (o = find_obj(id, CM_DESCRIPTION))) {
        remove_obj(o);
    }
    pthread_mutex_unlock(&table_mutex);

    return created->kind != 0;
}

static struct wl_proxy *hook_marshal_array_flags(struct wl_proxy *proxy,
        uint32_t opcode, const struct wl_interface *interface,
        uint32_t version, uint32_t flags, union wl_argument *args)
{
    struct cm_obj created = {0};
    bool creates = record_request(proxy, opcode, args, &created);

    struct wl_proxy *ret = real_marshal_array_flags(proxy, opcode, interface,
            version, flags, args);

    if (creates && ret) {
        created.id = object_id(ret);
        pthread_mutex_lock(&table_mutex);
        add_obj(&created);
        pthread_mutex_unlock(&table_mutex);
    }
    return ret;
}

static struct wl_proxy *hook_marshal_flags(struct wl_proxy *proxy,
        uint32_t opcode, const struct wl_interface *interface,
        uint32_t version, uint32_t flags, ...)
{
    union wl_argument args[WL_CLOSURE_MAX_ARGS];
    const char *sig = proxy_interface(proxy)->methods[opcode].signature;
    va_list ap;

    va_start(ap, flags);
    for (int i = 0; i < WL_CLOSURE_MAX_ARGS && *sig; sig++) {
        switch (*sig) {
        case 'i':
            args[i++].i = va_arg(ap, int32_t);
            break;
        case 'u':
            args[i++].u = va_arg(ap, uint32_t);
            break;
        case 'f':
            args[i++].f = va_arg(ap, wl_fixed_t);
            break;
        case 's':
            args[i++].s = va_arg(ap, const char *);
            break;
        case 'o':
        case 'n':
            args[i++].o = va_arg(ap, struct wl_object *);
            break;
        case 'a':
            args[i++].a = va_arg(ap, struct wl_array *);
            break;
        case 'h':
            args[i++].h = va_arg(ap, int32_t);
            break;
        }
    }
    va_end(ap);

    return hook_marshal_array_flags(proxy, opcode, interface, version, flags, args);
}

#ifdef R_GLOB_DAT

struct patch {
    const char *symbol;
    void *target;
    const char *object;
    int count;
};

static void patch_table(eh_obj_t *obj, const reloc_t *table, size_t size, struct patch *p)
{
    uintptr_t page_size = sysconf(_SC_PAGESIZE);
    uintptr_t relro_start = 0, relro_end = 0;
    for (int i = 0; i < obj->phnum; i++) {
        if (obj->phdr[i].p_type == PT_GNU_RELRO) {
            relro_start = obj->addr + obj->phdr[i].p_vaddr;
            relro_end = (relro_start + obj->phdr[i].p_memsz) & ~(page_size - 1);
        }
    }

    for (size_t i = 0; table && i < size / sizeof(reloc_t); i++) {
        size_t type = RELOC_TYPE(table[i].r_info);
        ElfW(Sym) *sym = &obj->symtab[ELFW_R_SYM(table[i].r_info)];
        if ((type != R_GLOB_DAT && type != R_JUMP_SLOT) || !sym->st_name ||
                strcmp(&obj->strtab[sym->st_name], p->symbol)) {
            continue;
        }

        void **slot = (void **)(obj->addr + table[i].r_offset);
        bool relro = (uintptr_t)slot >= relro_start && (uintptr_t)slot < relro_end;
        void *page = (void *)((uintptr_t)slot & ~(page_size - 1));
        if (relro && mprotect(page, page_size, PROT_READ | PROT_WRITE)) {
            continue;
        }
        __atomic_store_n(slot, p->target, __ATOMIC_SEQ_CST);
        if (relro) {
            mprotect(page, page_size, PROT_READ);
        }
        p->count++;
    }
}

static int patch_obj(eh_obj_t *obj, void *arg)
{
    struct patch *p = arg;
    if (p->object && strcmp(obj->name, p->object)) {
        return 0;
    }

    const reloc_t *tables[2] = {NULL, NULL};
    size_t sizes[2] = {0, 0};
    for (ElfW(Dyn) *d = obj->dynamic; d->d_tag != DT_NULL; d++) {
        uintptr_t ptr = d->d_un.d_ptr < obj->addr ? obj->addr + d->d_un.d_ptr : d->d_un.d_ptr;
        switch (d->d_tag) {
        case DT_RELOC:
            tables[0] = (const reloc_t *)ptr;
            break;
        case DT_RELOCSZ:
            sizes[0] = d->d_un.d_val;
            break;
        case DT_JMPREL:
            tables[1] = (const reloc_t *)ptr;
            break;
        case DT_PLTRELSZ:
            sizes[1] = d->d_un.d_val;
            break;
        }
    }
    patch_table(obj, tables[0], sizes[0], p);
    patch_table(obj, tables[1], sizes[1], p);
    return 0;
}

static void patch(struct patch *p)
{
    p->count = 0;
    eh_iterate_obj(patch_obj, p);
}

struct wl_lib {
    eh_obj_t obj;
    int count;
};

static int find_wayland(eh_obj_t *obj, void *arg)
{
    struct wl_lib *f = arg;
    if (strstr(obj->name, "libwayland-client.so") && !f->count++) {
        f->obj = *obj;
    }
    return 0;
}

static bool pin_self(void)
{
    Dl_info self;
    return dladdr((void *)pin_self, &self) &&
        dlopen(self.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
}

void wlcolor_install(void)
{
    static bool done;
    static const char *mode;

    pthread_mutex_lock(&install_mutex);
    if (done) {
        goto out;
    }
    if (!mode) {
        mode = getenv("OBS_VKCAPTURE_WL_HOOK");
        mode = mode ? mode : "";
    }
    if (!strcmp(mode, "off")) {
        done = true;
        goto out;
    }

    struct wl_lib f = {0};
    eh_iterate_obj(find_wayland, &f);
    if (f.count != 1) {
        if (f.count) {
            hlog("Multiple libwayland-client copies, not watching Wayland color space");
            done = true;
        }
        goto out;
    }

    if (!real_marshal_array_flags) {
        void *maf, *mf, *get_id;
        if (eh_find_sym(&f.obj, "wl_proxy_marshal_array_flags", &maf) ||
                eh_find_sym(&f.obj, "wl_proxy_marshal_flags", &mf) ||
                eh_find_sym(&f.obj, "wl_proxy_get_id", &get_id)) {
            hlog("libwayland-client < 1.20, not watching Wayland color space");
            done = true;
            goto out;
        }
        real_marshal_flags = mf;
        real_get_id = (uint32_t (*)(struct wl_proxy *))get_id;
        real_marshal_array_flags = (struct wl_proxy *(*)(struct wl_proxy *, uint32_t,
                const struct wl_interface *, uint32_t, uint32_t, union wl_argument *))maf;
    }

    struct patch p = {"wl_proxy_marshal_array_flags", (void *)hook_marshal_array_flags, f.obj.name, 0};
    if (strcmp(mode, "imports")) {
        patch(&p);
    }
    if (p.count) {
        done = true;
    } else if (!strcmp(mode, "got")) {
        hlog("No libwayland-client GOT slot, not watching Wayland color space");
        done = true;
        goto out;
    } else {
        p = (struct patch){"wl_proxy_marshal_flags", (void *)hook_marshal_flags, NULL, 0};
        patch(&p);
        if (!p.count) {
            hlog("No wl_proxy_marshal_flags imports, not watching Wayland color space");
            done = true;
            goto out;
        }
    }

    if (watching) {
        goto out;
    }
    if (!pin_self()) {
        p.target = p.object ? (void *)real_marshal_array_flags : real_marshal_flags;
        patch(&p);
        hlog("Failed to pin the layer, not watching Wayland color space");
        done = true;
        goto out;
    }
    hlog("Watching Wayland color space (%s, %d slots)", p.symbol, p.count);
    watching = true;

out:
    pthread_mutex_unlock(&install_mutex);
}

#else

void wlcolor_install(void)
{
}

#endif

uint32_t wlcolor_surface_id(void *wl_surface)
{
    pthread_mutex_lock(&install_mutex);
    bool ok = watching;
    pthread_mutex_unlock(&install_mutex);
    return ok ? object_id(wl_surface) : 0;
}

uint32_t wlcolor_generation(void)
{
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

VkColorSpaceKHR wlcolor_declared(uint32_t surface_id, VkColorSpaceKHR fallback)
{
    VkColorSpaceKHR color_space = NOT_DECLARED;

    pthread_mutex_lock(&table_mutex);
    for (size_t i = 0; surface_id && i < obj_count; i++) {
        if (objs[i].kind == CM_SURFACE && objs[i].surface_id == surface_id) {
            color_space = objs[i].color_space;
        }
    }
    pthread_mutex_unlock(&table_mutex);

    return color_space == NOT_DECLARED ? fallback : color_space;
}
