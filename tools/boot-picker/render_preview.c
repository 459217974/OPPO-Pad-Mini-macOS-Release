// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host renderer for the UniXNU boot picker: draws picker frames with the
// production PickerDraw.c / PickerModel.h and writes them as binary PPM.
//
//   render_preview <out dir> [face mark file]
//
// With a face mark file (the format of PickerDraw.h, made by
// make_private_mark.py) its mask is engraved into the Macintosh HD disk; a
// missing or rejected file leaves the disk plain, as on the device.
//
// Built and run by tools/boot-picker/render_preview.py, which also turns the
// PPM files into PNG. The countdown, hint and notice lines use the texts
// UiPicker.c takes from PickerModel.h; notices start as the English notes
// UniXNU keeps.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "PickerDraw.c"
#include "PickerModel.h"

static void
write_ppm (const char *dir, const char *name, const pk_canvas *c)
{
  char   path[1024];
  FILE   *f;
  pk_i32 x, y;

  snprintf (path, sizeof (path), "%s/%s.ppm", dir, name);
  f = fopen (path, "wb");
  if (f == NULL) {
    perror (path);
    exit (1);
  }

  fprintf (f, "P6\n%d %d\n255\n", c->w, c->h);
  for (y = 0; y < c->h; y++) {
    for (x = 0; x < c->w; x++) {
      pk_u32 p = c->px[y * c->stride + x];
      unsigned char rgb[3] = { (unsigned char)(p >> 16), (unsigned char)(p >> 8), (unsigned char)p };

      fwrite (rgb, 1, 3, f);
    }
  }

  fclose (f);
  printf ("%s\n", path);
}

static const pk_u16 *
u16 (const char *s)
{
  static pk_u16 pool[16][160];
  static int    next;
  pk_u16        *out = pool[next++ % 16];
  int           i;

  for (i = 0; s[i] != 0 && i < 159; i++) {
    out[i] = (pk_u16)(unsigned char)s[i];
  }

  out[i] = 0;
  return out;
}

// The entries of a unixnu.toml made from the template with the Android entry, plus the
// exit entry the picker adds.
static void
installed_entries (pkm_entry *e, pk_u32 *count, int with_other)
{
  pk_u32 n = 0;

  e[n++] = (pkm_entry){ PKM_XNU, 0, 0, "macos-stable", u16 ("\\EFI\\UniXNU\\Payloads\\kernel-stable.macho"),
                        u16 ("OPPO Pad Mini (OPD2515) - macOS 27.3 (Stable)") };
  e[n++] = (pkm_entry){ PKM_XNU, 0, 0, "macos-next", u16 ("\\EFI\\UniXNU\\Payloads\\kernel-next.macho"),
                        u16 ("OPPO Pad Mini (OPD2515) - macOS 27.3 (Next / Canary)") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_RESET, 0, "reset", 0, u16 ("Restart") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_SHUTDOWN, 0, "shutdown", 0, u16 ("Power off") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_TOOLS, 0, "tools", 0, u16 ("UEFI Tools") };
  e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "opd-android", u16 ("\\EFI\\UniXNU\\Tools\\ABL_normal.efi"), u16 ("Android (ABL_normal.efi)") };
  if (with_other) {
    e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "shell", u16 ("\\EFI\\Tools\\Shell.efi"), u16 ("UEFI Shell") };
  }

  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_EXIT, 0, "picker-exit", 0, u16 ("Boot Menu") };
  *count = n;
}

typedef struct {
  const char *name;
  pk_i32     w, h;
  int        with_other;
  pk_u32     focus;          // PKM_NONE: the default tile
  pk_i32     remaining_ms;   // < 0: no countdown
  const char *notice;
} shot;

int
main (int argc, char **argv)
{
  static const shot shots[] = {
    { "portrait-countdown-3s",       1680, 2520, 0, PKM_NONE, 3000, "" },
    { "portrait-countdown-1s",       1680, 2520, 0, PKM_NONE, 1100, "" },
    { "portrait-android-selected",   1680, 2520, 0, 1,        -1,   "" },
    { "portrait-restart-selected",   1680, 2520, 0, 4,        -1,   "" },
    { "portrait-returned-notice",    1680, 2520, 0, 1,        -1,   "'Android (ABL_normal.efi)' returned: Not Found" },
    { "portrait-three-disks",        1680, 2520, 1, PKM_NONE, 2400, "" },
    { "landscape-countdown-3s",      2520, 1680, 0, PKM_NONE, 3000, "" },
    { "landscape-countdown-2s",      2520, 1680, 0, PKM_NONE, 1900, "" },
    { "landscape-android-selected",  2520, 1680, 0, 1,        -1,   "" },
    { "landscape-menu-selected",     2520, 1680, 0, 2,        -1,   "" },
    { "landscape-three-disks",       2520, 1680, 1, 2,        -1,   "Boot guard: next failed 2/2 -> fallback stable" },
  };
  const char *dir = (argc > 1) ? argv[1] : ".";
  static unsigned char mark_file[PK_MARK_MAX_FILE + 1];
  pk_mark    mark;
  int        has_mark = 0;
  size_t     i;

  if (argc > 2) {
    FILE   *f = fopen (argv[2], "rb");
    size_t got = 0;

    if (f != NULL) {
      got = fread (mark_file, 1, sizeof (mark_file), f);
      fclose (f);
    }

    has_mark = pk_mark_parse (mark_file, (pk_u32)got, &mark);
    fprintf (stderr, "%s: %s\n", argv[2], has_mark ? "face mark engraved" : "missing or rejected, face left plain");
  }

  for (i = 0; i < sizeof (shots) / sizeof (shots[0]); i++) {
    const shot *sh = &shots[i];
    pkm_entry  e[16];
    pk_u32     n;
    pk_scene   s;
    pkm_map    map;
    pk_layout  lay;
    pk_canvas  c;
    pk_u32     def = 1;          // default = "macos-next"

    memset (&s, 0, sizeof (s));
    installed_entries (e, &n, sh->with_other);
    if (!pkm_build (e, n, def, 0, &s, &map)) {
      fprintf (stderr, "%s: no tiles\n", sh->name);
      return 1;
    }

    if (!pk_layout_compute (&lay, sh->w, sh->h, s.tile_count, s.button_count)) {
      fprintf (stderr, "%s: layout does not fit\n", sh->name);
      return 1;
    }

    s.focus        = (sh->focus == PKM_NONE) ? map.default_tile : sh->focus;
    s.remaining_ms = sh->remaining_ms;
    s.total_ms     = (sh->remaining_ms >= 0) ? 3000 : 0;
    pkm_status_text (sh->remaining_ms, s.status, sizeof (s.status));
    snprintf (s.hint, sizeof (s.hint), "%s", PKM_TEXT_HINT);
    pkm_notice_text (sh->notice, e, n, &s, &map, s.notice, sizeof (s.notice));
    s.mac_mark = has_mark ? &mark : NULL;

    c.w      = sh->w;
    c.h      = sh->h;
    c.stride = sh->w;
    c.px     = calloc ((size_t)c.w * c.h, sizeof (pk_u32));
    pk_draw_background (&c);
    pk_draw_scene (&c, &lay, &s);
    write_ppm (dir, sh->name, &c);
    free (c.px);
  }

  return 0;
}
