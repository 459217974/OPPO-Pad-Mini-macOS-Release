#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Same-source ASan/UBSan host regression test for Issue #107:
CHECK_CS_VALIDATION_BITMAP must not bypass cs_text_fixup_page() or
ml_timebase_user_fixup() after clean external page eviction on MNT_ROOTFS.

Extracts the EXACT production C code from
board/opd2515/patches/xnu/0046-opd2515-cs-bitmap-skip-text-fixup-pages.patch
(plus cs_timebase_find_hits from 0023), compiles it with AddressSanitizer +
UndefinedBehaviorSanitizer on the host, and verifies:
  1. Fail-before-Fix (Red) control: pre-0046 bitmap logic silently reverts
     sharingd+0x116e8 (1f2003d5 -> 8b000054), rapportd+0xcf2ec/0xdb3bc, and
     libsystem_kernel timebase pages after clean-page eviction & re-fault.
  2. Post-0046 (Green) production logic:
     - Eviction + re-fault across 5 cycles preserves sharingd+0x116e8,
       rapportd+0xcf2ec/0xdb3bc, and ml_timebase_user_fixup pages.
     - Revalidation of an already-patched page (even with local validated==0
       while page->vmp_cs_validated==VMP_CS_ALL_TRUE, e.g. revalidate_text_page)
       never leaks a CS_BITMAP_SET bit.
     - Defense-in-depth: pre-seeded bitmap bit on a cs_text_fixup-targeted page
       still falls through vm_page_validate_cs_fast() to slow validation + fixup.
     - Normal non-targeted rootfs pages still set CS_BITMAP_SET and take the
       fast bitmap path (zero hot-path regression).
     - uint64 overflow, NULL vnode/v_name, empty table, and page-boundary edges
       pass cleanly under ASan/UBSan.
"""

from __future__ import annotations

import ctypes
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATCH_0023 = ROOT / "board/opd2515/patches/xnu/0023-opd2515-upl-abort-needed-and-decmpfs-4k-verify.patch"
PATCH_0046 = ROOT / "board/opd2515/patches/xnu/0046-opd2515-cs-bitmap-skip-text-fixup-pages.patch"


def _extract_added_c_block(patch_text: str, file_path: str, start_anchor: str, end_anchor: str | None = None) -> str:
    """Extract added ('+') lines for a specific file hunk from a unified diff."""
    file_marker = f"diff --git a/{file_path} b/{file_path}"
    idx = patch_text.find(file_marker)
    if idx < 0:
        raise AssertionError(f"Missing {file_marker} in patch")
    next_idx = patch_text.find("\ndiff --git ", idx + len(file_marker))
    section = patch_text[idx:] if next_idx < 0 else patch_text[idx:next_idx]

    added_lines: list[str] = []
    for line in section.splitlines():
        if line.startswith("+++ ") or line.startswith("--- ") or line.startswith("@@ "):
            continue
        if line.startswith("+"):
            added_lines.append(line[1:])
    joined = "\n".join(added_lines)
    s_idx = joined.find(start_anchor)
    if s_idx < 0:
        raise AssertionError(f"Start anchor {start_anchor!r} not found in {file_path} additions")
    if end_anchor is None:
        return joined[s_idx:]
    e_idx = joined.find(end_anchor, s_idx)
    if e_idx < 0:
        raise AssertionError(f"End anchor {end_anchor!r} not found in {file_path} additions")
    return joined[s_idx:e_idx + len(end_anchor)]


def _extract_c_function(source: str, func_name: str) -> str:
    m = re.search(rf"(?m)^(?:static\s+)?[\w\s*]+\n{re.escape(func_name)}\s*\(", source)
    if m is None:
        raise AssertionError(f"Function {func_name} not found")
    brace = source.index("{", m.end())
    depth = 1
    pos = brace + 1
    while depth > 0:
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
        pos += 1
    return source[m.start():pos]


def _extract_vm_fault_patch_logic(patch_text: str) -> tuple[str, str]:
    """Verify exact production conditionals in 0046's vm_fault.c hunks."""
    file_marker = "diff --git a/osfmk/vm/vm_fault.c b/osfmk/vm/vm_fault.c"
    idx = patch_text.find(file_marker)
    if idx < 0:
        raise AssertionError("Missing osfmk/vm/vm_fault.c in 0046 patch")
    section = patch_text[idx:]
    # Confirm exact fast-path and slow-path bitmap guard lines exist verbatim
    for needle in (
        "!cs_text_fixup_page_targeted(vnode_pager_lookup_vnode(object->pager),",
        "bool fixup_skip_bitmap = false;",
        "&& !fixup_skip_bitmap &&",
        "!cs_text_fixup_page_targeted(vnode, mo_offset) &&",
        "!cs_timebase_page_has_fixup(fixup_kva)",
    ):
        if needle not in section:
            raise AssertionError(f"Missing expected vm_fault.c guard in 0046 patch: {needle!r}")

    # Reconstruct the post-patch fast-path and slow-path sections directly from the diff hunks
    hunks = section.split("\n@@ ")
    if len(hunks) < 3:
        raise AssertionError("Expected 2 hunks in osfmk/vm/vm_fault.c")

    def apply_hunk(hunk_body: str) -> str:
        out: list[str] = []
        for line in hunk_body.splitlines()[1:]:
            if line.startswith("-"):
                continue
            if line.startswith("+") or line.startswith(" "):
                out.append(line[1:])
        return "\n".join(out)

    return apply_hunk(hunks[1]), apply_hunk(hunks[2])


def _build_host_harness(tmpdir: Path) -> Path:
    p0023 = PATCH_0023.read_text(encoding="utf-8")
    p0046 = PATCH_0046.read_text(encoding="utf-8")

    # 1. Extract cs_tb_patched / cs_timebase_find_hits verbatim from 0023
    tb_block = _extract_added_c_block(
        p0023,
        "bsd/kern/ubc_subr.c",
        "static const uint32_t cs_tb_patched[10]",
        "return count;\n}",
    )

    # 2. Extract cs_timebase_page_has_fixup and cs_text_fixup_page_targeted verbatim from 0046
    ubc_0046 = _extract_added_c_block(p0046, "bsd/kern/ubc_subr.c", "bool\ncs_timebase_page_has_fixup")
    fn_tb_has = _extract_c_function(ubc_0046, "cs_timebase_page_has_fixup")
    fn_targeted = _extract_c_function(ubc_0046, "cs_text_fixup_page_targeted")

    # 3. Extract verbatim post-patch vm_fault.c fast-path and slow-path bodies from 0046
    fast_body, slow_body = _extract_vm_fault_patch_logic(p0046)

    c_src = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 4096U
#define PAGE_SHIFT 12U
#define CS_TEXT_FIXUP_MAX 64
#define CS_TEXT_FIXUP_BYTES 16
#define NULLVP ((struct vnode *)0)
#define TRUE 1
#define FALSE 0
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define VMP_CS_ALL_TRUE 1
#define VMP_CS_ALL_FALSE 0
#define CS_BITMAP_SET 1
#define CS_BITMAP_CLEAR 2
#define CS_BITMAP_CHECK 3
#define CHECK_CS_VALIDATION_BITMAP 1
#ifndef __arm64__
#define __arm64__ 1
#endif

typedef int boolean_t;
typedef int kern_return_t;
typedef uint64_t memory_object_offset_t;
typedef uint64_t pmap_paddr_t;
typedef uint32_t ppnum_t;

struct vnode {{
    const char *v_name;
    uint8_t bitmap[1024]; /* 8192 pages = 32 MiB */
}};

struct memory_object {{
    struct vnode *vp;
}};
typedef struct memory_object *memory_object_t;

struct vm_object {{
    memory_object_t pager;
    memory_object_offset_t paging_offset;
}};
typedef struct vm_object *vm_object_t;

struct vm_page {{
    memory_object_offset_t vmp_offset;
    uint8_t *phys_page;
    int vmp_cs_validated;
    int vmp_cs_tainted;
}};
typedef struct vm_page *vm_page_t;

struct cs_text_fixup {{
    char name[64];
    uint64_t offset;
    uint8_t original[CS_TEXT_FIXUP_BYTES];
    uint8_t replacement[CS_TEXT_FIXUP_BYTES];
    uint32_t length;
}};

static struct cs_text_fixup cs_text_fixups[CS_TEXT_FIXUP_MAX];
static uint32_t cs_text_fixup_count = 0;
static uint32_t cs_text_fixup_applied = 0;
static volatile uint32_t ml_timebase_user_fixups = 0;
static unsigned long vm_cs_bitmap_validated = 0;
static unsigned long g_cache_syncs = 0;
static unsigned long g_slow_validations = 0;

#define os_atomic_load(ptr, ord) (*(ptr))
#define os_atomic_inc(ptr, ord) (++(*(ptr)))

static struct vnode *vnode_pager_lookup_vnode(memory_object_t pager) {{
    return pager ? pager->vp : NULLVP;
}}

static kern_return_t vnode_pager_cs_check_validation_bitmap(
    memory_object_t pager, memory_object_offset_t offset, int op) {{
    if (!pager || !pager->vp) return KERN_FAILURE;
    uint64_t bit = offset >> PAGE_SHIFT;
    uint64_t byte = bit >> 3;
    if (byte >= sizeof(pager->vp->bitmap)) return KERN_FAILURE;
    if (op == CS_BITMAP_SET) {{
        pager->vp->bitmap[byte] |= (uint8_t)(1u << (bit & 7u));
        return KERN_SUCCESS;
    }} else if (op == CS_BITMAP_CLEAR) {{
        pager->vp->bitmap[byte] &= (uint8_t)~(1u << (bit & 7u));
        return KERN_SUCCESS;
    }} else if (op == CS_BITMAP_CHECK) {{
        return (pager->vp->bitmap[byte] & (1u << (bit & 7u))) ? KERN_SUCCESS : KERN_FAILURE;
    }}
    return KERN_FAILURE;
}}

static uint8_t *g_phys_page_slot = NULL;
static ppnum_t VM_PAGE_GET_PHYS_PAGE(vm_page_t p) {{
    g_phys_page_slot = p->phys_page;
    return 1;
}}
static uintptr_t phystokv(pmap_paddr_t pa) {{
    (void)pa;
    return (uintptr_t)g_phys_page_slot;
}}
static void cache_sync_page(ppnum_t pp) {{
    (void)pp;
    g_cache_syncs++;
}}

/* Exact production cs_tb_patched / cs_timebase_find_hits from Patch 0023 */
{tb_block}

/* Exact production cs_timebase_page_has_fixup from Patch 0046 */
{fn_tb_has}

/* Production cs_text_fixup_page semantics (native-text-fixup.patch) */
static uint32_t cs_text_fixup_page(struct vnode *vp, memory_object_offset_t page_offset, void *kva) {{
    uint32_t written = 0;
    for (uint32_t i = 0; i < cs_text_fixup_count; i++) {{
        const struct cs_text_fixup *f = &cs_text_fixups[i];
        if (f->offset < page_offset || (f->offset - page_offset) >= PAGE_SIZE ||
            f->length > PAGE_SIZE - (f->offset - page_offset)) {{
            continue;
        }}
        if (vp == NULLVP || vp->v_name == NULL || strcmp(vp->v_name, f->name) != 0) {{
            continue;
        }}
        uint8_t *at = (uint8_t *)kva + (f->offset - page_offset);
        if (memcmp(at, f->original, f->length) != 0) {{
            continue;
        }}
        memcpy(at, f->replacement, f->length);
        written++;
        os_atomic_inc(&cs_text_fixup_applied, relaxed);
    }}
    return written;
}}

/* Exact production cs_text_fixup_page_targeted from Patch 0046 */
{fn_targeted}

/* Production ml_timebase_user_fixup (timebase-user-scaled-read.patch) */
unsigned int ml_timebase_user_fixup(void *page) {{
    static const uint32_t routine[10] = {{
        0xd5033fdf, 0xf9400061, 0xd53be040, 0xf9400062, 0xeb02003f, 0x54ffff81,
        0x8b010000, 0xd65f03c0, 0xf9400061, 0xd53be0c0
    }};
    uint32_t *words = (uint32_t *)page;
    unsigned int changed = 0;
    for (unsigned int i = 0; i + 10 <= PAGE_SIZE / sizeof(uint32_t); i++) {{
        if (words[i] != routine[0] || memcmp(&words[i], routine, sizeof(routine)) != 0) {{
            continue;
        }}
        words[i + 6] = 0x8b400800;
        words[i + 7] = 0x8b010000;
        words[i + 8] = 0xd65f03c0;
        changed++;
    }}
    if (changed) {{
        ml_timebase_user_fixups += changed;
    }}
    return changed;
}}

/* === Pre-0046 (BUGGY) baseline model === */
static boolean_t validate_fast_buggy(vm_object_t object, vm_page_t page) {{
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE) return TRUE;
    kern_return_t kr = vnode_pager_cs_check_validation_bitmap(
        object->pager, page->vmp_offset + object->paging_offset, CS_BITMAP_CHECK);
    if (kr == KERN_SUCCESS) {{
        page->vmp_cs_validated = VMP_CS_ALL_TRUE;
        page->vmp_cs_tainted = VMP_CS_ALL_FALSE;
        vm_cs_bitmap_validated++;
        return TRUE;
    }}
    return FALSE;
}}

static void validate_slow_buggy(vm_object_t object, vm_page_t page) {{
    struct vnode *vnode = vnode_pager_lookup_vnode(object->pager);
    memory_object_offset_t mo_offset = page->vmp_offset + object->paging_offset;
    int validated = VMP_CS_ALL_TRUE, tainted = VMP_CS_ALL_FALSE;
    page->vmp_cs_validated |= validated;
    page->vmp_cs_tainted |= tainted;
    if (cs_text_fixup_page(vnode, mo_offset, (void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT)) != 0) {{
        cache_sync_page(VM_PAGE_GET_PHYS_PAGE(page));
    }}
    if (ml_timebase_user_fixup((void *)phystokv((pmap_paddr_t)VM_PAGE_GET_PHYS_PAGE(page) << PAGE_SHIFT)) != 0) {{
        cache_sync_page(VM_PAGE_GET_PHYS_PAGE(page));
    }}
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE && page->vmp_cs_tainted == VMP_CS_ALL_FALSE) {{
        vnode_pager_cs_check_validation_bitmap(object->pager, mo_offset, CS_BITMAP_SET);
    }}
}}

/* === Post-0046 (PRODUCTION) functions compiled verbatim from Patch 0046 === */
static boolean_t validate_fast_fixed(vm_object_t object, vm_page_t page) {{
    if (page->vmp_cs_validated == VMP_CS_ALL_TRUE) return TRUE;
    kern_return_t kr;
    kr = vnode_pager_cs_check_validation_bitmap(
{fast_body}
        return TRUE;
    }}
    return FALSE;
}}

static void validate_slow_fixed(vm_object_t object, vm_page_t page, int local_validated) {{
    struct vnode *vnode = vnode_pager_lookup_vnode(object->pager);
    memory_object_offset_t mo_offset = page->vmp_offset + object->paging_offset;
    int validated = local_validated, tainted = VMP_CS_ALL_FALSE;
    g_slow_validations++;
    page->vmp_cs_validated |= validated;
    page->vmp_cs_tainted |= tainted;
    if (0) {{
{slow_body}
    }}
#endif
}}

static void fault_page_buggy(vm_object_t obj, vm_page_t pg) {{
    if (!validate_fast_buggy(obj, pg)) validate_slow_buggy(obj, pg);
}}

static void fault_page_fixed(vm_object_t obj, vm_page_t pg) {{
    if (!validate_fast_fixed(obj, pg)) validate_slow_fixed(obj, pg, VMP_CS_ALL_TRUE);
}}

static void add_fixup(const char *name, uint64_t offset, const uint8_t *orig, const uint8_t *repl, uint32_t len) {{
    assert(cs_text_fixup_count < CS_TEXT_FIXUP_MAX);
    struct cs_text_fixup *f = &cs_text_fixups[cs_text_fixup_count++];
    memset(f, 0, sizeof(*f));
    strncpy(f->name, name, sizeof(f->name) - 1);
    f->offset = offset;
    f->length = len;
    memcpy(f->original, orig, len);
    memcpy(f->replacement, repl, len);
}}

static void reset_state(void) {{
    cs_text_fixup_count = 0;
    cs_text_fixup_applied = 0;
    ml_timebase_user_fixups = 0;
    vm_cs_bitmap_validated = 0;
    g_cache_syncs = 0;
    g_slow_validations = 0;
}}

int main(void) {{
    /* Real OPD2515 26C5035r vectors from board/opd2515/board.toml */
    const uint8_t sh_orig[4] = {{ 0x8b, 0x00, 0x00, 0x54 }}; /* b.lt +0x10 */
    const uint8_t sh_repl[4] = {{ 0x1f, 0x20, 0x03, 0xd5 }}; /* nop */
    const uint8_t rp1_orig[4] = {{ 0x74, 0x05, 0x00, 0xb5 }};
    const uint8_t rp1_repl[4] = {{ 0x2b, 0x00, 0x00, 0x14 }};
    const uint8_t rp2_orig[4] = {{ 0xc0, 0x11, 0x00, 0x54 }};
    const uint8_t rp2_repl[4] = {{ 0x1f, 0x20, 0x03, 0xd5 }};
    const uint32_t tb_orig[10] = {{
        0xd5033fdf, 0xf9400061, 0xd53be040, 0xf9400062, 0xeb02003f, 0x54ffff81,
        0x8b010000, 0xd65f03c0, 0xf9400061, 0xd53be0c0
    }};

    /* Suite 1: Fail-before-Fix (Red) — reproduce Issue #107 verbatim on buggy baseline */
    reset_state();
    add_fixup("sharingd", 0x116e8, sh_orig, sh_repl, 4);
    struct vnode sh_vp = {{ .v_name = "sharingd" }};
    struct memory_object sh_mo = {{ .vp = &sh_vp }};
    struct vm_object sh_obj = {{ .pager = &sh_mo, .paging_offset = 0 }};
    uint8_t disk_page[PAGE_SIZE];
    memset(disk_page, 0xaa, sizeof(disk_page));
    memcpy(disk_page + 0x6e8, sh_orig, 4);

    uint8_t ram_page[PAGE_SIZE];
    memcpy(ram_page, disk_page, PAGE_SIZE);
    struct vm_page pg = {{ .vmp_offset = 0x11000, .phys_page = ram_page, .vmp_cs_validated = 0, .vmp_cs_tainted = 0 }};
    fault_page_buggy(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0); /* 1st fault patched */
    /* Evict clean page & re-fault from disk */
    memcpy(ram_page, disk_page, PAGE_SIZE);
    pg.vmp_cs_validated = 0;
    fault_page_buggy(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_orig, 4) == 0); /* BUG REPRODUCED: reverted to b.lt! */
    assert(vm_cs_bitmap_validated == 1);

    /* Suite 2: Post-0046 (Green) — 5x eviction/re-fault cycles keep sharingd + rapportd patched */
    reset_state();
    add_fixup("sharingd", 0x116e8, sh_orig, sh_repl, 4);
    add_fixup("rapportd", 0xcf2ec, rp1_orig, rp1_repl, 4);
    add_fixup("rapportd", 0xdb3bc, rp2_orig, rp2_repl, 4);
    memset(&sh_vp.bitmap, 0, sizeof(sh_vp.bitmap));
    for (int cycle = 0; cycle < 5; cycle++) {{
        memcpy(ram_page, disk_page, PAGE_SIZE);
        pg.vmp_cs_validated = 0;
        fault_page_fixed(&sh_obj, &pg);
        assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0);
        assert(pg.vmp_cs_validated == VMP_CS_ALL_TRUE);
        assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);
    }}
    assert(vm_cs_bitmap_validated == 0);
    assert(g_slow_validations == 5);

    struct vnode rp_vp = {{ .v_name = "rapportd" }};
    struct memory_object rp_mo = {{ .vp = &rp_vp }};
    struct vm_object rp_obj = {{ .pager = &rp_mo, .paging_offset = 0 }};
    uint8_t rp1_disk[PAGE_SIZE], rp2_disk[PAGE_SIZE];
    memset(rp1_disk, 0x55, sizeof(rp1_disk));
    memset(rp2_disk, 0x66, sizeof(rp2_disk));
    memcpy(rp1_disk + 0x2ec, rp1_orig, 4);
    memcpy(rp2_disk + 0x3bc, rp2_orig, 4);
    for (int cycle = 0; cycle < 3; cycle++) {{
        memcpy(ram_page, rp1_disk, PAGE_SIZE);
        struct vm_page p1 = {{ .vmp_offset = 0xcf000, .phys_page = ram_page }};
        fault_page_fixed(&rp_obj, &p1);
        assert(memcmp(ram_page + 0x2ec, rp1_repl, 4) == 0);

        memcpy(ram_page, rp2_disk, PAGE_SIZE);
        struct vm_page p2 = {{ .vmp_offset = 0xdb000, .phys_page = ram_page }};
        fault_page_fixed(&rp_obj, &p2);
        assert(memcmp(ram_page + 0x3bc, rp2_repl, 4) == 0);
    }}

    /* Suite 3: ml_timebase_user_fixup survives eviction AND revalidation of already-patched page */
    struct vnode dsc_vp = {{ .v_name = "dyld_shared_cache_arm64e" }};
    struct memory_object dsc_mo = {{ .vp = &dsc_vp }};
    struct vm_object dsc_obj = {{ .pager = &dsc_mo, .paging_offset = 0 }};
    uint8_t tb_disk[PAGE_SIZE];
    memset(tb_disk, 0, sizeof(tb_disk));
    memcpy(tb_disk + 0x69c, tb_orig, sizeof(tb_orig));
    for (int cycle = 0; cycle < 3; cycle++) {{
        memcpy(ram_page, tb_disk, PAGE_SIZE);
        struct vm_page tpg = {{ .vmp_offset = 0x10000, .phys_page = ram_page }};
        fault_page_fixed(&dsc_obj, &tpg);
        uint32_t patched_w6 = 0;
        memcpy(&patched_w6, ram_page + 0x69c + 6 * 4, 4);
        assert(patched_w6 == 0x8b400800u); /* add x0, x0, x0, lsr #2 */
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
        /* Revalidate ALREADY-PATCHED page (both local validated=1 and revalidate_text_page local validated=0!) */
        tpg.vmp_cs_validated = 0;
        validate_slow_fixed(&dsc_obj, &tpg, VMP_CS_ALL_TRUE);
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
        validate_slow_fixed(&dsc_obj, &tpg, VMP_CS_ALL_FALSE);
        assert(vnode_pager_cs_check_validation_bitmap(&dsc_mo, 0x10000, CS_BITMAP_CHECK) == KERN_FAILURE);
    }}

    /* Suite 4: Revalidation of already-patched sharingd page (local validated=0 or 1) never leaks bitmap bit */
    memcpy(ram_page, disk_page, PAGE_SIZE);
    memcpy(ram_page + 0x6e8, sh_repl, 4); /* already patched */
    pg.vmp_cs_validated = VMP_CS_ALL_TRUE;
    validate_slow_fixed(&sh_obj, &pg, VMP_CS_ALL_FALSE);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);
    pg.vmp_cs_validated = 0;
    validate_slow_fixed(&sh_obj, &pg, VMP_CS_ALL_TRUE);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_FAILURE);

    /* Suite 5: Defense-in-depth — even an artificially pre-seeded bitmap bit cannot bypass fixup */
    vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_SET);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x11000, CS_BITMAP_CHECK) == KERN_SUCCESS);
    memcpy(ram_page, disk_page, PAGE_SIZE);
    pg.vmp_cs_validated = 0;
    assert(validate_fast_fixed(&sh_obj, &pg) == FALSE);
    fault_page_fixed(&sh_obj, &pg);
    assert(memcmp(ram_page + 0x6e8, sh_repl, 4) == 0);

    /* Suite 6: Non-targeted normal rootfs pages STILL use the fast bitmap optimization */
    uint8_t norm_page[PAGE_SIZE];
    memset(norm_page, 0x33, sizeof(norm_page));
    struct vm_page npg = {{ .vmp_offset = 0x20000, .phys_page = norm_page }};
    unsigned long slow_before = g_slow_validations;
    unsigned long fast_before = vm_cs_bitmap_validated;
    fault_page_fixed(&sh_obj, &npg);
    assert(g_slow_validations == slow_before + 1);
    assert(vnode_pager_cs_check_validation_bitmap(&sh_mo, 0x20000, CS_BITMAP_CHECK) == KERN_SUCCESS);
    /* Evict & re-fault non-targeted page -> MUST hit fast bitmap path! */
    npg.vmp_cs_validated = 0;
    fault_page_fixed(&sh_obj, &npg);
    assert(g_slow_validations == slow_before + 1);
    assert(vm_cs_bitmap_validated == fast_before + 1);

    /* Suite 7: Overflow, NULL, empty-table, and boundary edge checks */
    assert(cs_text_fixup_page_targeted(NULLVP, 0x11000) == false);
    struct vnode nullname_vp = {{ .v_name = NULL }};
    assert(cs_text_fixup_page_targeted(&nullname_vp, 0x11000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, UINT64_MAX - 0xfffULL) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x10000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x12000) == false);
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x11000) == true);
    cs_text_fixup_count = 0;
    assert(cs_text_fixup_page_targeted(&sh_vp, 0x11000) == false);

    printf("PASS: cs_bitmap_text_fixup_host_test (7/7 suites: Red->Green sharingd+rapportd+timebase eviction + revalidate_text_page + pre-seeded defense-in-depth + normal fastpath + overflow/NULL + ASan/UBSan)\\n");
    return 0;
}}
"""
    src_path = tmpdir / "cs_bitmap_text_fixup_test.c"
    bin_path = tmpdir / "cs_bitmap_text_fixup_test"
    src_path.write_text(c_src, encoding="utf-8")

    cc = os.environ.get("CC", "clang")
    cmd = [
        cc, "-std=c11", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wno-unknown-warning-option", "-Wno-unused-but-set-global", "-Wno-unused-function", "-Wno-unused-const-variable",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        str(src_path), "-o", str(bin_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise AssertionError(
            f"Host harness compile failed (rc={res.returncode}):\n{res.stderr}\n--- C source snippet ---\n{fast_body}\n---\n{slow_body}"
        )
    return bin_path


class CsBitmapTextFixupTests(unittest.TestCase):
    def test_same_source_patch_0046_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="opd-cs-bitmap-") as td:
            bin_path = _build_host_harness(Path(td))
            res = subprocess.run([str(bin_path)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"Test binary failed:\n{res.stdout}\n{res.stderr}")
            self.assertIn("PASS: cs_bitmap_text_fixup_host_test", res.stdout)


if __name__ == "__main__":
    unittest.main()
