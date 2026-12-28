// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan test of the UniXNU boot picker's shared production
// sources (PickerDraw.c, PickerModel.h from
// board/opd2515/unixnu-patches/0002-boot-picker.patch).
// Expected values come from arithmetic definitions (integer square root,
// compass angles), from the entries of a unixnu.toml made from the template, and from
// properties of the drawing (what a countdown tick may touch), not from the
// code under test.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "PickerDraw.c"
#include "PickerModel.h"

static int  groups;

#define CHECK(c)                                                       \
  do {                                                                 \
    if (!(c)) {                                                        \
      fprintf (stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      exit (1);                                                        \
    }                                                                  \
  } while (0)

static const pk_u16 *
u16 (const char *s)
{
  static pk_u16  pool[32][200];
  static int     next;
  pk_u16         *out = pool[next++ % 32];
  int            i;

  for (i = 0; s[i] != 0 && i < 199; i++) {
    out[i] = (pk_u16)(unsigned char)s[i];
  }

  out[i] = 0;
  return out;
}

static void
test_isqrt (void)
{
  pk_u64  v;
  pk_u64  samples[] = { 0, 1, 2, 3, 4, 15, 16, 17, 65535, 65536, 4294967295ull, 4294967296ull,
                        416000000000ull, 0xFFFFFFFFFFFFull };
  size_t  i;

  for (v = 0; v < 70000; v++) {
    pk_u64  r = pk_isqrt64 (v);

    CHECK (r * r <= v && (r + 1) * (r + 1) > v);
  }

  for (i = 0; i < sizeof (samples) / sizeof (samples[0]); i++) {
    pk_u64  r = pk_isqrt64 (samples[i]);

    CHECK (r * r <= samples[i] && (r + 1) * (r + 1) > samples[i]);
  }

  groups++;
}

static int
near (pk_u32 a, pk_u32 b, pk_u32 tol)
{
  pk_u32  d = (a > b) ? a - b : b - a;

  if (d > 32768) {
    d = 65536 - d;
  }

  return d <= tol;
}

static void
test_angle (void)
{
  // Clockwise from straight up, y down: N 0, E 1/4, S 1/2, W 3/4 turn.
  CHECK (pk_angle (0, -100) == 0);
  CHECK (pk_angle (100, 0) == 16384);
  CHECK (pk_angle (0, 100) == 32768);
  CHECK (pk_angle (-100, 0) == 49152);
  CHECK (near (pk_angle (100, -100), 8192, 1));
  CHECK (near (pk_angle (100, 100), 24576, 1));
  CHECK (near (pk_angle (-100, 100), 40960, 1));
  CHECK (near (pk_angle (-100, -100), 57344, 1));
  // 30 degrees east of north: atan(tan 30) = 1/12 turn = 5461.
  CHECK (near (pk_angle (57735, -100000), 5461, 30));
  // Monotonic around the circle.
  {
    pk_u32  prev = 0;
    int     k;

    for (k = 1; k < 360; k++) {
      pk_i32  x = Sin ((pk_u32)k * 65536 / 360);
      pk_i32  y = -Cos ((pk_u32)k * 65536 / 360);
      pk_u32  a = pk_angle (x, y);

      CHECK (a > prev);
      CHECK (near (a, (pk_u32)k * 65536 / 360, 200));
      prev = a;
    }
  }

  groups++;
}

static void
test_same_path (void)
{
  CHECK (pkm_same_path (u16 ("\\EFI\\UniXNU\\Picker\\UniXNUPicker.efi"), u16 ("\\EFI\\UniXNU\\Picker\\UniXNUPicker.efi")));
  CHECK (pkm_same_path (u16 ("\\EFI\\UniXNU\\Picker\\UniXNUPicker.efi"), u16 ("\\efi\\unixnu/PICKER\\unixnupicker.EFI")));
  CHECK (pkm_same_path (u16 ("EFI\\UniXNU\\Picker\\UniXNUPicker.efi"), u16 ("\\\\EFI\\\\UniXNU\\Picker\\UniXNUPicker.efi\\")));
  CHECK (!pkm_same_path (u16 ("\\EFI\\UniXNU\\Picker\\UniXNUPicker.efi"), u16 ("\\EFI\\UniXNU\\UniXNUPicker.efi")));
  CHECK (!pkm_same_path (u16 ("\\EFI\\UniXNU\\Tools\\ABL_normal.efi"), u16 ("\\EFI\\UniXNU\\Picker\\UniXNUPicker.efi")));
  CHECK (!pkm_same_path (u16 ("\\EFI\\BOOT\\BOOTAA64.EFI"), u16 ("\\EFI\\BOOT\\BOOTAA64.EF")));
  CHECK (!pkm_same_path (0, u16 ("\\a")));
  groups++;
}

static void
test_options (void)
{
  char    id[16];
  pk_u32  rot = 7;
  pk_i32  to  = -1000;

  pkm_parse_options (u16 ("default=macos-next rotate=90"), 30, id, sizeof (id), &rot, &to);
  CHECK (strcmp (id, "macos-next") == 0 && rot == 90 && to == -1000);

  rot = 7;
  pkm_parse_options (u16 ("  rotate=45 junk default=a"), 40, id, sizeof (id), &rot, &to);
  CHECK (strcmp (id, "a") == 0 && rot == 7);

  pkm_parse_options (u16 ("rotate=270"), 10, id, sizeof (id), &rot, &to);
  CHECK (id[0] == 0 && rot == 270);

  // timeout=: -1 waits, 0..60 seconds; anything else leaves it alone.
  pkm_parse_options (u16 ("default=macos-next timeout=3 rotate=90"), 40, id, sizeof (id), &rot, &to);
  CHECK (strcmp (id, "macos-next") == 0 && rot == 90 && to == 3);
  pkm_parse_options (u16 ("timeout=-1"), 10, id, sizeof (id), &rot, &to);
  CHECK (to == -1);
  pkm_parse_options (u16 ("timeout=0"), 9, id, sizeof (id), &rot, &to);
  CHECK (to == 0);
  pkm_parse_options (u16 ("timeout=60"), 10, id, sizeof (id), &rot, &to);
  CHECK (to == 60);
  {
    static const char  *bad[] = {
      "timeout=61", "timeout=", "timeout=-2", "timeout=-", "timeout=3s", "timeout=99999999999", "timeout=-10", "timeouts=3"
    };
    unsigned           i;

    for (i = 0; i < sizeof (bad) / sizeof (bad[0]); i++) {
      to = 7;
      pkm_parse_options (u16 (bad[i]), (pk_u32)strlen (bad[i]), id, sizeof (id), &rot, &to);
      CHECK (to == 7);
    }
  }

  // An id longer than the buffer is cut, never overrun.
  pkm_parse_options (u16 ("default=abcdefghijklmnopqrstuvwxyz"), 40, id, sizeof (id), &rot, &to);
  CHECK (strlen (id) == sizeof (id) - 1);

  // Length bounds the scan: nothing past len is read.
  pkm_parse_options (u16 ("default=xyz"), 9, id, sizeof (id), &rot, &to);
  CHECK (strcmp (id, "x") == 0);
  to = 7;
  pkm_parse_options (u16 ("timeout=12"), 9, id, sizeof (id), &rot, &to);
  CHECK (to == 1);

  // Firmware boot-option data that is not text leaves all of them alone.
  {
    pk_u16  bin[4] = { 0x0001, 0xFFFF, 0x2020, 0 };

    rot = 0;
    to  = 7;
    pkm_parse_options (bin, 4, id, sizeof (id), &rot, &to);
    CHECK (id[0] == 0 && rot == 0 && to == 7);
  }

  pkm_parse_options (0, 0, id, sizeof (id), &rot, &to);
  CHECK (id[0] == 0);
  groups++;
}

// The entries of a unixnu.toml made from the template, with the Android entry, in its order.
static pk_u32
installed (pkm_entry *e, int with_picker_exit)
{
  pk_u32  n = 0;

  e[n++] = (pkm_entry){ PKM_XNU, 0, 0, "macos-stable", u16 ("\\EFI\\UniXNU\\Payloads\\kernel-stable.macho"),
                        u16 ("OPPO Pad Mini (OPD2515) - macOS 27.3 (Stable)") };
  e[n++] = (pkm_entry){ PKM_XNU, 0, 0, "macos-next", u16 ("\\EFI\\UniXNU\\Payloads\\kernel-next.macho"),
                        u16 ("OPPO Pad Mini (OPD2515) - macOS 27.3 (Next / Canary)") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_RESET, 0, "reset", 0, u16 ("Restart") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_SHUTDOWN, 0, "shutdown", 0, u16 ("Power off") };
  e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_TOOLS, 0, "tools", 0, u16 ("UEFI Tools") };
  e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "opd-android", u16 ("\\EFI\\UniXNU\\Tools\\ABL_normal.efi"), u16 ("Android (ABL_normal.efi)") };
  if (with_picker_exit) {
    e[n++] = (pkm_entry){ PKM_ACTION, PKM_ACT_EXIT, 0, "picker-exit", 0, u16 ("Boot Menu") };
  }

  return n;
}

static void
test_build (void)
{
  pkm_entry  e[12];
  pk_scene   s;
  pkm_map    m;
  pk_u32     n = installed (e, 1);

  // default = macos-next (index 1), fallback = macos-stable (0).
  memset (&s, 0, sizeof (s));
  CHECK (pkm_build (e, n, 1, 0, &s, &m));
  CHECK (s.tile_count == 2 && s.button_count == 3);
  CHECK (m.tile_entry[0] == 1 && strcmp (s.tiles[0].name, "Macintosh HD") == 0 && s.tiles[0].icon == PK_ICON_MAC_DISK);
  CHECK (strcmp (s.tiles[0].caption, "macOS 27.3 (Next / Canary)") == 0);
  CHECK (m.tile_entry[1] == 5 && strcmp (s.tiles[1].name, "Android") == 0 && s.tiles[1].icon == PK_ICON_ANDROID_DISK);
  // Buttons in the order the volume keys reach them after the disks: Options
  // (the text boot menu) at the end of the row, then Shut Down and Restart.
  CHECK (m.button_entry[0] == 6 && s.buttons[0].kind == PK_BUTTON_MENU && strcmp (s.buttons[0].label, "\xe9\x80\x89\xe9\xa1\xb9") == 0);
  CHECK (m.button_entry[1] == 3 && s.buttons[1].kind == PK_BUTTON_SHUTDOWN && strcmp (s.buttons[1].label, "\xe5\x85\xb3\xe6\x9c\xba") == 0);
  CHECK (m.button_entry[2] == 2 && s.buttons[2].kind == PK_BUTTON_RESTART &&
         strcmp (s.buttons[2].label, "\xe9\x87\x8d\xe6\x96\xb0\xe5\x90\xaf\xe5\x8a\xa8") == 0);
  CHECK (m.default_tile == 0);

  // Boot Guard tripped: the default became macos-stable; the disk follows it.
  CHECK (pkm_build (e, n, 0, 0, &s, &m));
  CHECK (m.tile_entry[0] == 0 && m.default_tile == 0);
  CHECK (strcmp (s.tiles[0].caption, "macOS 27.3 (Stable)") == 0);

  // Android as default: macOS is the first xnu entry that is not the fallback.
  CHECK (pkm_build (e, n, 5, 0, &s, &m));
  CHECK (m.tile_entry[0] == 1 && m.tile_entry[1] == 5 && m.default_tile == 1);

  // An action as default has no disk.
  CHECK (pkm_build (e, n, 2, 0, &s, &m));
  CHECK (m.default_tile == PKM_NONE);

  // Entries that ask first stay in the text menu.
  e[5].confirm = 1;
  CHECK (pkm_build (e, n, 1, 0, &s, &m));
  CHECK (s.tile_count == 1);
  e[5].confirm = 0;

  // Other efi entries become generic disks, at most PK_MAX_TILES.
  e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "shell", u16 ("\\EFI\\Tools\\Shell.efi"), u16 ("UEFI Shell") };
  e[n++] = (pkm_entry){ PKM_LINUX, 0, 0, "linux", u16 ("\\vmlinuz"), 0 };
  e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "x", u16 ("\\x.efi"), u16 ("X") };
  CHECK (pkm_build (e, n, 1, 0, &s, &m));
  CHECK (s.tile_count == PK_MAX_TILES);
  CHECK (strcmp (s.tiles[2].name, "UEFI Shell") == 0 && s.tiles[2].icon == PK_ICON_DISK);
  CHECK (strcmp (s.tiles[3].name, "linux") == 0);

  // The countdown line: whole seconds rounded up, then the text; nothing
  // once the countdown has stopped.
  {
    char  st[PK_TEXT_MAX * 2];
    char  small[2];

    pkm_status_text (3000, st, sizeof (st));
    CHECK (strcmp (st, "3 \xe7\xa7\x92\xe5\x90\x8e\xe8\x87\xaa\xe5\x8a\xa8\xe5\x90\xaf\xe5\x8a\xa8") == 0);
    pkm_status_text (2001, st, sizeof (st));
    CHECK (st[0] == '3' && st[1] == ' ');
    pkm_status_text (100, st, sizeof (st));
    CHECK (st[0] == '1' && st[1] == ' ');
    pkm_status_text (60000, st, sizeof (st));
    CHECK (st[0] == '6' && st[1] == '0' && st[2] == ' ');
    pkm_status_text (-1, st, sizeof (st));
    CHECK (st[0] == 0);
    pkm_status_text (60000, small, sizeof (small));
    CHECK (strcmp (small, "6") == 0);
  }

  // Notices: English notes become Chinese; a boot attempt names the disk.
  {
    char  nt[PK_TEXT_MAX * 2];
    char  tiny[4];

    n = installed (e, 1);
    CHECK (pkm_build (e, n, 1, 0, &s, &m));
    pkm_notice_text ("'Android (ABL_normal.efi)' returned: Not Found", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "Android" PKM_TEXT_QUOTE_CLOSE) == 0);
    // Any xnu entry is the Macintosh HD disk, the tile or not.
    pkm_notice_text ("'OPPO Pad Mini (OPD2515) - macOS 27.3 (Stable)' returned: Load Error", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "Macintosh HD" PKM_TEXT_QUOTE_CLOSE) == 0);
    pkm_notice_text ("'Android (ABL_normal.efi)' cancelled", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_CANCELLED PKM_TEXT_QUOTE_OPEN "Android" PKM_TEXT_QUOTE_CLOSE) == 0);
    // An entry that is not a disk keeps its title; so does an unknown one.
    pkm_notice_text ("'UEFI Shell' returned: Aborted", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "UEFI Shell" PKM_TEXT_QUOTE_CLOSE) == 0);
    pkm_notice_text ("'Gone' returned: Not Found", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "Gone" PKM_TEXT_QUOTE_CLOSE) == 0);
    // A quote inside the title: the last "' returned: " ends it.
    pkm_notice_text ("'It's' returned: Aborted", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "It's" PKM_TEXT_QUOTE_CLOSE) == 0);
    pkm_notice_text ("Boot guard: next failed 2/2 -> fallback stable", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FELL_BACK) == 0);
    pkm_notice_text ("Boot guard: fallback active (3 fail) -> stable", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_FELL_BACK) == 0);
    pkm_notice_text ("Boot guard: next unconfirmed (1/2), retrying", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_RETRYING) == 0);
    pkm_notice_text ("Restart to Android requested", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, PKM_TEXT_ANDROID_ASKED) == 0);
    // Anything else, and a quote without its ending, is copied.
    pkm_notice_text ("driver x: y", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, "driver x: y") == 0);
    pkm_notice_text ("'Android (ABL_norm", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, "'Android (ABL_norm") == 0);
    pkm_notice_text ("' cancelled", e, n, &s, &m, nt, sizeof (nt));
    CHECK (strcmp (nt, "' cancelled") == 0);
    // Small buffers stay terminated.
    pkm_notice_text ("'Android (ABL_normal.efi)' returned: Not Found", e, n, &s, &m, tiny, sizeof (tiny));
    CHECK (strlen (tiny) == 3);
  }

  // Nothing bootable: no picker.
  {
    pkm_entry  only[2] = {
      { PKM_ACTION, PKM_ACT_RESET, 0, "reset", 0, 0 },
      { PKM_ACTION, PKM_ACT_EXIT, 0, "exit", 0, 0 },
    };

    CHECK (!pkm_build (only, 2, 0, PKM_NONE, &s, &m));
  }

  groups++;
}

static int
rect_inside (const pk_rect *r, pk_i32 w, pk_i32 h)
{
  return r->x0 >= 0 && r->y0 >= 0 && r->x1 <= w && r->y1 <= h && r->x0 < r->x1 && r->y0 < r->y1;
}

static void
test_layout (void)
{
  static const pk_i32  sizes[][2] = {
    { 1680, 2520 }, { 2520, 1680 }, { 1200, 1920 }, { 1920, 1200 }, { 1080, 1920 }, { 1920, 1080 }, { 1280, 800 }, { 800, 1280 }
  };
  size_t               k;
  pk_u32               t;
  pk_u32               b;
  pk_layout            lay;
  pk_i32               name_top, name_bottom, small_top, small_bottom;

  InkOf (&gPkFontName, &name_top, &name_bottom);
  InkOf (&gPkFontSmall, &small_top, &small_bottom);
  for (k = 0; k < sizeof (sizes) / sizeof (sizes[0]); k++) {
    pk_i32  w = sizes[k][0];
    pk_i32  h = sizes[k][1];

    for (t = 1; t <= PK_MAX_TILES; t++) {
      for (b = 0; b <= 3; b++) {
        pk_u32   slots = t + (b > 0);
        int      fits  = pk_layout_compute (&lay, w, h, t, b);
        pk_rect  last;
        pk_rect  tick;
        pk_u32   i;

        // Both tablet orientations and every landscape size with a short
        // side of 1080 or more take any count; narrower portrait panels take
        // up to three row items (two disks and Options). The rest fall back
        // to the text menu, where the fixed-size text would not fit.
        if ((Min (w, h) >= 1080) && ((w >= 1600) || (w > h) || (slots <= 3))) {
          CHECK (fits);
        }

        if (!fits) {
          continue;
        }

        CHECK (lay.portrait == (h > w));
        for (i = 0; i < t; i++) {
          CHECK (rect_inside (&lay.tiles[i], w, h));
          CHECK (i == 0 || lay.tiles[i].x0 > lay.tiles[i - 1].x1);
          CHECK (lay.tiles[i].x1 - lay.tiles[i].x0 > lay.icon);
          CHECK (lay.tiles[i].y0 == lay.tiles[0].y0 && lay.tiles[i].y1 == lay.tiles[0].y1);
        }

        // Text drawn at its fixed size is never cut: the longest disk name
        // fits inside the focus outline.
        CHECK (NameFont (Unit (&lay)) != 0);
        CHECK (pk_text_width (NameFont (Unit (&lay)), TEXT_LONG_NAME) <= NameRoom (Unit (&lay)));
        CHECK (NameRoom (Unit (&lay)) < lay.tiles[0].x1 - lay.tiles[0].x0 - 2 * lay.ring_t);

        // One centred row: the disks, then Options when there are buttons.
        last = (b > 0) ? lay.buttons[PK_BUTTON_MENU] : lay.tiles[t - 1];
        CHECK (rect_inside (&last, w, h));
        CHECK (last.x0 >= lay.tiles[t - 1].x0);
        CHECK (Abs (lay.tiles[0].x0 + last.x1 - w) <= 1);

        // Top to bottom: status line, row, Continue button, countdown, Shut Down and Restart.
        CHECK (lay.hint_base == lay.notice_base);
        CHECK (lay.hint_base + gPkFontSmall.descent <= lay.content.y0);
        CHECK (lay.content.y0 <= lay.tiles[0].y0 && lay.content.y1 == h && lay.content.x0 == 0 && lay.content.x1 == w);
        CHECK (lay.tiles[0].y0 + lay.name_base + name_bottom < lay.tiles[0].y1);
        CHECK (lay.tiles[0].y1 < lay.go_cy - lay.go_r);
        CHECK (lay.go_cy + lay.go_r < lay.status_base - small_top);
        // The Continue button holds its text.
        CHECK (2 * lay.go_r > name_top + name_bottom);
        CHECK (2 * lay.ring_r >= pk_text_width (&gPkFontName, TEXT_CONTINUE) + lay.go_r);
        tick = pk_countdown_rect (&lay, 0);
        CHECK (rect_inside (&tick, w, h) && tick.y0 >= lay.content.y0);
        CHECK (tick.y0 > lay.go_cy + lay.go_r && tick.y1 > lay.status_base);
        if (b > 0) {
          const pk_rect  *sd = &lay.buttons[PK_BUTTON_SHUTDOWN];
          const pk_rect  *rs = &lay.buttons[PK_BUTTON_RESTART];

          CHECK (rect_inside (sd, w, h) && rect_inside (rs, w, h));
          CHECK (sd->x1 < rs->x0 && sd->y0 == rs->y0 && Abs (sd->x0 + rs->x1 - w) <= 1);
          CHECK (tick.y1 <= sd->y0);
          CHECK (sd->y1 < lay.button_label_base - name_top);
          CHECK (lay.button_label_base + name_bottom < h);
        }
      }
    }
  }

  // With the installed entries, wherever the layout fits, the disk names and
  // the Shut Down and Restart labels are drawn in full.
  {
    pkm_entry  e[12];
    pk_u32     n = installed (e, 1);
    pk_scene   s;
    pkm_map    m;

    memset (&s, 0, sizeof (s));
    CHECK (pkm_build (e, n, 1, 0, &s, &m));
    for (k = 0; k < sizeof (sizes) / sizeof (sizes[0]); k++) {
      PLACE   p;
      pk_u32  i;

      if (!pk_layout_compute (&lay, sizes[k][0], sizes[k][1], s.tile_count, s.button_count)) {
        continue;
      }

      Arrange (&lay, &s, &p);
      CHECK (p.low_count == 2);
      for (i = 0; i < s.tile_count; i++) {
        CHECK (pk_text_width (NameFont (p.u), s.tiles[i].name) <= NameRoom (p.u));
      }

      CHECK (pk_text_width (NameFont (p.u), s.buttons[0].label) <= NameRoom (p.u));
      for (i = 0; i < 2; i++) {
        CHECK (pk_text_width (&gPkFontName, s.buttons[p.low_button[i]].label) <= LowRoom (&lay, &s, &p, (pk_i32)i));
      }
    }
  }

  // Too small or too narrow for the row: the text menu.
  CHECK (!pk_layout_compute (&lay, 640, 480, 2, 3));
  CHECK (!pk_layout_compute (&lay, 800, 1280, PK_MAX_TILES, 3));
  // Panels where the text would not fit the outline or the row.
  CHECK (!pk_layout_compute (&lay, 800, 1280, 2, 3));
  CHECK (!pk_layout_compute (&lay, 1280, 800, 2, 3));
  CHECK (!pk_layout_compute (&lay, 639, 900, 2, 3));
  CHECK (!pk_layout_compute (&lay, 1680, 2520, 0, 3));
  CHECK (!pk_layout_compute (&lay, 1680, 2520, PK_MAX_TILES + 1, 3));
  CHECK (!pk_layout_compute (&lay, 1680, 2520, 2, PK_MAX_BUTTONS + 1));
  groups++;
}

static void
test_fit_text (void)
{
  char    out[64];
  pk_i32  wide = pk_text_width (&gPkFontName, "Macintosh HD");

  pk_fit_text (&gPkFontName, "Macintosh HD", wide, out, sizeof (out));
  CHECK (strcmp (out, "Macintosh HD") == 0);
  pk_fit_text (&gPkFontName, "Macintosh HD", wide - 1, out, sizeof (out));
  CHECK (strlen (out) > 3 && strcmp (out + strlen (out) - 3, "...") == 0);
  CHECK (pk_text_width (&gPkFontName, out) <= wide - 1);
  // No space left in front of the dots.
  CHECK (out[strlen (out) - 4] != ' ');
  pk_fit_text (&gPkFontName, "Macintosh HD", 1, out, sizeof (out));
  CHECK (strcmp (out, "...") == 0);
  // Small buffers stay terminated.
  pk_fit_text (&gPkFontName, "Macintosh HD", 100000, out, 5);
  CHECK (strlen (out) == 4);

  // UTF-8 is cut between characters, never inside one.
  {
    const char  *restart = PKM_TEXT_RESTART;
    pk_i32      two      = pk_text_width (&gPkFontName, "\xe9\x87\x8d\xe6\x96\xb0");

    CHECK (pk_text_width (&gPkFontName, restart) == 4 * gPkFontName.size);
    pk_fit_text (&gPkFontName, restart, two + pk_text_width (&gPkFontName, "..."), out, sizeof (out));
    CHECK (strcmp (out, "\xe9\x87\x8d\xe6\x96\xb0...") == 0);
    pk_fit_text (&gPkFontName, restart, 100000, out, 8);
    CHECK (strcmp (out, "\xe9\x87\x8d\xe6\x96\xb0") == 0);
    // A sequence cut short draws as '?' per byte and is not read past its end.
    CHECK (pk_text_width (&gPkFontName, "\xe9\x87") == 2 * pk_text_width (&gPkFontName, "?"));
  }

  // Every character the picker shows is in the font it is drawn with.
  {
    static const char  *names[] = {
      "Macintosh HD", "Android", PKM_TEXT_OPTIONS, PKM_TEXT_SHUT_DOWN, PKM_TEXT_RESTART, TEXT_CONTINUE
    };
    static const char  *small[] = {
      PKM_TEXT_HINT, PKM_TEXT_NO_INPUT, PKM_TEXT_CONFIG_ERROR, PKM_TEXT_FAILED PKM_TEXT_QUOTE_OPEN "Android" PKM_TEXT_QUOTE_CLOSE,
      PKM_TEXT_CANCELLED, PKM_TEXT_FELL_BACK, PKM_TEXT_RETRYING, PKM_TEXT_ANDROID_ASKED
    };
    char               st[PK_TEXT_MAX * 2];
    size_t             i;
    pk_i32             ms;

    for (i = 0; i < sizeof (names) / sizeof (names[0]); i++) {
      const char  *p = names[i];

      while (*p != 0) {
        CHECK (FindGlyph (&gPkFontName, NextChar (&p)) != 0);
      }
    }

    // The row's names, drawn in the small font where the row is narrow.
    for (i = 0; i < 3; i++) {
      const char  *p = names[i];

      while (*p != 0) {
        CHECK (FindGlyph (&gPkFontSmall, NextChar (&p)) != 0);
      }
    }

    for (i = 0; i < sizeof (small) / sizeof (small[0]); i++) {
      const char  *p = small[i];

      CHECK (strlen (small[i]) < sizeof (((pk_scene *)0)->hint));
      while (*p != 0) {
        CHECK (FindGlyph (&gPkFontSmall, NextChar (&p)) != 0);
      }
    }

    for (ms = 0; ms <= 60000; ms += 1000) {
      const char  *p = st;

      pkm_status_text (ms, st, sizeof (st));
      while (*p != 0) {
        CHECK (FindGlyph (&gPkFontSmall, NextChar (&p)) != 0);
      }
    }
  }
  groups++;
}

static void
test_rotate (void)
{
  static const pk_u32  rots[] = { 0, 90, 180, 270 };
  pk_i32               lw = 7;
  pk_i32               lh = 5;
  size_t               r;

  for (r = 0; r < 4; r++) {
    int     seen[64] = { 0 };
    pk_i32  pw = (rots[r] == 90 || rots[r] == 270) ? lh : lw;
    pk_i32  ph = (rots[r] == 90 || rots[r] == 270) ? lw : lh;
    pk_i32  x;
    pk_i32  y;

    for (y = 0; y < lh; y++) {
      for (x = 0; x < lw; x++) {
        pk_i32  px;
        pk_i32  py;

        pkm_rotate_point (rots[r], lw, lh, x, y, &px, &py);
        CHECK (px >= 0 && py >= 0 && px < pw && py < ph);
        CHECK (!seen[py * pw + px]);
        seen[py * pw + px] = 1;
      }
    }
  }

  // 90 degrees clockwise: the logical top-left corner lands at the panel's top-right.
  {
    pk_i32  px;
    pk_i32  py;

    pkm_rotate_point (90, lw, lh, 0, 0, &px, &py);
    CHECK (px == lh - 1 && py == 0);
  }

  groups++;
}

static pk_u32 *
render (pk_i32 w, pk_i32 h, const pk_scene *s, const pk_layout *lay)
{
  pk_canvas  c;

  c.w      = w;
  c.h      = h;
  c.stride = w;
  c.px     = calloc ((size_t)w * h, sizeof (pk_u32));
  CHECK (c.px != NULL);
  pk_draw_background (&c);
  pk_draw_scene (&c, lay, s);
  return c.px;
}

static double
luma (const pk_u32 *px, pk_i32 stride, const pk_rect *r)
{
  double  sum = 0;
  pk_i32  x;
  pk_i32  y;

  for (y = r->y0; y < r->y1; y++) {
    for (x = r->x0; x < r->x1; x++) {
      pk_u32  p = px[y * stride + x];

      sum += ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255);
    }
  }

  return sum / ((double)(r->x1 - r->x0) * (r->y1 - r->y0));
}

static void
test_draw (void)
{
  static const pk_i32  sizes[][2] = { { 1680, 2520 }, { 2520, 1680 } };
  size_t               k;

  for (k = 0; k < 2; k++) {
    pk_i32     w = sizes[k][0];
    pk_i32     h = sizes[k][1];
    pkm_entry  e[12];
    pk_u32     n = installed (e, 1);
    pk_scene   s;
    pkm_map    m;
    pk_layout  lay;
    pk_u32     *a;
    pk_u32     *b;
    pk_rect    tick;
    pk_i32     x;
    pk_i32     y;
    size_t     diff_outside = 0;
    size_t     diff_inside  = 0;

    memset (&s, 0, sizeof (s));
    CHECK (pkm_build (e, n, 1, 0, &s, &m));
    CHECK (pk_layout_compute (&lay, w, h, s.tile_count, s.button_count));
    s.focus        = 0;
    s.total_ms     = 3000;
    s.remaining_ms = 3000;
    pkm_status_text (3000, s.status, sizeof (s.status));
    snprintf (s.hint, sizeof (s.hint), "%s", PKM_TEXT_HINT);
    a              = render (w, h, &s, &lay);

    // The background is black; the focused tile has the grey outline along its
    // edge, the other none.
    {
      pk_rect  corner = { 0, h - 4, 4, h };
      pk_rect  t0     = { lay.tiles[0].x0 + 40, lay.tiles[0].y1 - 4, lay.tiles[0].x1 - 40, lay.tiles[0].y1 };
      pk_rect  t1     = { lay.tiles[1].x0 + 40, lay.tiles[1].y1 - 4, lay.tiles[1].x1 - 40, lay.tiles[1].y1 };

      CHECK (luma (a, w, &corner) == 0);
      CHECK (luma (a, w, &t0) > 60);
      CHECK (luma (a, w, &t1) == 0);
    }

    // A countdown tick changes pixels only inside pk_countdown_rect, which is
    // all the picker copies to the screen on a tick.
    s.remaining_ms = 1100;
    pkm_status_text (1100, s.status, sizeof (s.status));
    b              = render (w, h, &s, &lay);
    tick           = pk_countdown_rect (&lay, &s);
    for (y = 0; y < h; y++) {
      for (x = 0; x < w; x++) {
        int  in = (x >= tick.x0 && x < tick.x1 && y >= tick.y0 && y < tick.y1);

        if (a[y * w + x] != b[y * w + x]) {
          if (in) {
            diff_inside++;
          } else {
            diff_outside++;
          }
        }
      }
    }

    CHECK (diff_outside == 0);
    CHECK (diff_inside > 100);
    free (b);

    // Moving the focus changes nothing above the content rectangle. The
    // Continue button goes with the focus to Options and away from the row
    // for Shut Down; the countdown goes when it stops.
    {
      pk_i32   g0 = (lay.tiles[0].x0 + lay.tiles[0].x1) / 2;
      pk_i32   gm = (lay.buttons[PK_BUTTON_MENU].x0 + lay.buttons[PK_BUTTON_MENU].x1) / 2;
      pk_rect  go0 = { g0 - lay.ring_r / 2, lay.go_cy - lay.go_r / 2, g0 + lay.ring_r / 2, lay.go_cy + lay.go_r / 2 };
      pk_rect  gom = { gm - lay.ring_r / 2, lay.go_cy - lay.go_r / 2, gm + lay.ring_r / 2, lay.go_cy + lay.go_r / 2 };
      pk_rect  sd  = lay.buttons[PK_BUTTON_SHUTDOWN];
      pk_rect  ring = { sd.x0 - 4, sd.y0 - (sd.y1 - sd.y0), sd.x1 + 4, sd.y0 - 4 };
      pk_u32   f;

      CHECK (luma (a, w, &go0) > 200 && luma (a, w, &gom) == 0);
      for (f = 1; f < s.tile_count + s.button_count; f++) {
        s.focus        = f;
        s.remaining_ms = -1;
        pkm_status_text (-1, s.status, sizeof (s.status));
        b              = render (w, h, &s, &lay);
        for (y = 0; y < lay.content.y0; y++) {
          CHECK (memcmp (&a[y * w], &b[y * w], (size_t)w * sizeof (pk_u32)) == 0);
        }

        CHECK (luma (b, w, &tick) == 0);
        if (f == s.tile_count) {
          CHECK (luma (b, w, &go0) == 0 && luma (b, w, &gom) > 200);
        }

        if (f == s.tile_count + 1) {
          CHECK (luma (b, w, &go0) == 0 && luma (b, w, &gom) == 0);
          CHECK (luma (b, w, &ring) > 0 && luma (a, w, &ring) == 0);
        }

        free (b);
      }
    }

    free (a);
  }

  groups++;
}

// A face mark file as PickerDraw.h describes it, written here from that
// description: header, FNV-1a 32 of the mask, mask bytes from fill.
static pk_u32
make_mark (pk_u8 *out, pk_u32 w, pk_u32 h, int fill)
{
  pk_u32  hash = 2166136261u;
  pk_u32  i;

  memcpy (out, "PKMK", 4);
  out[4]  = 1;
  out[5]  = 1;
  out[6]  = (pk_u8)w;
  out[7]  = (pk_u8)(w >> 8);
  out[8]  = (pk_u8)h;
  out[9]  = (pk_u8)(h >> 8);
  out[10] = 0;
  out[11] = 0;
  for (i = 0; i < w * h; i++) {
    pk_u32  x = i % w;
    pk_u32  y = i / w;

    // fill 0: a disc; 1: every byte 255; 2: noise.
    if (fill == 0) {
      pk_i32  dx = (pk_i32)(2 * x + 1) - (pk_i32)w;
      pk_i32  dy = (pk_i32)(2 * y + 1) - (pk_i32)h;

      out[16 + i] = (pk_u8)((dx * dx + dy * dy < (pk_i32)(w * w) * 3 / 4) ? 255 : 0);
    } else if (fill == 1) {
      out[16 + i] = 255;
    } else {
      out[16 + i] = (pk_u8)rand ();
    }

    hash ^= out[16 + i];
    hash *= 16777619u;
  }

  out[12] = (pk_u8)hash;
  out[13] = (pk_u8)(hash >> 8);
  out[14] = (pk_u8)(hash >> 16);
  out[15] = (pk_u8)(hash >> 24);
  return 16 + w * h;
}

// Pixels that differ between two frames, and the box round them.
static size_t
frame_diff (const pk_u32 *a, const pk_u32 *b, pk_i32 w, pk_i32 h, pk_rect *box)
{
  size_t  n = 0;
  pk_i32  x;
  pk_i32  y;

  box->x0 = w;
  box->y0 = h;
  box->x1 = 0;
  box->y1 = 0;
  for (y = 0; y < h; y++) {
    for (x = 0; x < w; x++) {
      if (a[y * w + x] != b[y * w + x]) {
        n++;
        box->x0 = (x < box->x0) ? x : box->x0;
        box->y0 = (y < box->y0) ? y : box->y0;
        box->x1 = (x + 1 > box->x1) ? x + 1 : box->x1;
        box->y1 = (y + 1 > box->y1) ? y + 1 : box->y1;
      }
    }
  }

  return n;
}

static void
test_mark (void)
{
  static pk_u8  file[PK_MARK_MAX_FILE + 64];
  pk_u8         *copy;
  pk_mark       m;
  pk_u32        size;
  pk_u32        i;
  int           k;

  // A good file: the mask is the bytes after the header.
  size = make_mark (file, 40, 48, 0);
  CHECK (size == 16 + 40 * 48);
  CHECK (pk_mark_parse (file, size, &m) == 1);
  CHECK (m.w == 40 && m.h == 48 && m.alpha == file + 16);
  CHECK (m.alpha[24 * 40 + 20] == 255 && m.alpha[0] == 0);
  CHECK (pk_mark_parse (file, size, NULL) == 0);
  size = make_mark (file, PK_MARK_MIN_DIM, PK_MARK_MAX_DIM, 2);
  CHECK (pk_mark_parse (file, size, &m) == 1);
  size = make_mark (file, PK_MARK_MAX_DIM, PK_MARK_MAX_DIM, 2);   // The largest file.
  CHECK (size == PK_MARK_MAX_FILE && pk_mark_parse (file, size, &m) == 1);

  // Truncated: every shorter length fails, and the copy sits at the end of
  // its own allocation so that ASan catches any read past it.
  size = make_mark (file, 40, 48, 0);
  for (i = 0; i < size; i++) {
    copy = malloc (i + 1);
    CHECK (copy != NULL);
    memcpy (copy, file, i);
    m.w = 1;
    CHECK (pk_mark_parse (copy, i, &m) == 0);
    CHECK (m.alpha == NULL && m.w == 0 && m.h == 0);
    free (copy);
  }

  CHECK (pk_mark_parse (NULL, size, &m) == 0);
  CHECK (pk_mark_parse (file, size + 1, &m) == 0);   // A spare byte after the mask.

  // Oversized: longer than PK_MARK_MAX_FILE, or dimensions out of range.
  size = make_mark (file, PK_MARK_MAX_DIM, PK_MARK_MAX_DIM, 1);
  file[size] = 0;
  CHECK (pk_mark_parse (file, size + 1, &m) == 0);
  size = make_mark (file, 257, 16, 1);
  CHECK (pk_mark_parse (file, size, &m) == 0);
  size = make_mark (file, 16, 300, 1);
  CHECK (pk_mark_parse (file, size, &m) == 0);
  size = make_mark (file, PK_MARK_MIN_DIM - 1, 16, 1);
  CHECK (pk_mark_parse (file, size, &m) == 0);
  CHECK (pk_mark_parse (file, 0xFFFFFFFFu, &m) == 0);

  // Bad magic, version, kind, reserved field or checksum.
  for (k = 0; k < 9; k++) {
    static const int  at[9] = { 0, 1, 2, 3, 4, 5, 10, 11, 12 };

    size = make_mark (file, 40, 48, 0);
    file[at[k]] ^= 0x20;
    CHECK (pk_mark_parse (file, size, &m) == 0);
  }

  size = make_mark (file, 40, 48, 0);
  file[16 + 100] ^= 1;
  CHECK (pk_mark_parse (file, size, &m) == 0);

  // Random bytes and random damage to a good file never pass with a size
  // that does not match the header, and never read outside the buffer.
  srand (7);
  for (i = 0; i < 3000; i++) {
    pk_u32  len = (pk_u32)rand () % 4000;
    pk_u32  j;

    copy = malloc (len + 1);
    CHECK (copy != NULL);
    if (i % 2) {
      make_mark (file, 8 + (pk_u32)rand () % 40, 8 + (pk_u32)rand () % 40, 2);
      memcpy (copy, file, len);
      if (len > 0) {
        copy[(pk_u32)rand () % len] ^= (pk_u8)(1 + rand () % 255);
      }
    } else {
      for (j = 0; j < len; j++) {
        copy[j] = (pk_u8)rand ();
      }

      if (len >= 4) {
        memcpy (copy, "PKMK", 4);
      }
    }

    if (pk_mark_parse (copy, len, &m)) {
      CHECK (len == 16u + (pk_u32)m.w * m.h && m.alpha == copy + 16);
    }

    free (copy);
  }

  // Drawing. Without a mark (absent file, or a zeroed scene) the Macintosh HD
  // disk is drawn exactly as the plain third disk; with one, only pixels
  // inside the Macintosh HD disk change. The Android disk differs from the
  // plain one when the robot is built in.
  {
    static const pk_i32  sizes[][2] = { { 2520, 1680 }, { 1680, 2520 } };
    size_t               z;

    for (z = 0; z < 2; z++) {
      pk_i32     w = sizes[z][0];
      pk_i32     h = sizes[z][1];
      pkm_entry  e[12];
      pk_u32     n = installed (e, 1);
      pk_scene   s;
      pkm_map    map;
      pk_layout  lay;
      pk_u32     *plain;
      pk_u32     *marked;
      pk_rect    box;
      pk_rect    disk[3];
      pk_i32     dw;
      pk_i32     dh;
      pk_i32     x;
      pk_i32     y;
      pk_u32     t;
      size_t     changed;

      e[n++] = (pkm_entry){ PKM_EFI, 0, 0, "shell", u16 ("\\EFI\\Tools\\Shell.efi"), u16 ("UEFI Shell") };
      memset (&s, 0, sizeof (s));
      CHECK (pkm_build (e, n, 1, 0, &s, &map));
      CHECK (s.tile_count == 3 && s.tiles[0].icon == PK_ICON_MAC_DISK && s.tiles[1].icon == PK_ICON_ANDROID_DISK &&
             s.tiles[2].icon == PK_ICON_DISK);
      CHECK (pk_layout_compute (&lay, w, h, s.tile_count, s.button_count));
      s.focus        = 3;                        // Options: no outline over the disks.
      s.remaining_ms = -1;
      CHECK (s.mac_mark == NULL);
      plain = render (w, h, &s, &lay);

      dw = Px (Unit (&lay), G_DISK_W);
      dh = Px (Unit (&lay), G_DISK_H);
      for (t = 0; t < 3; t++) {
        pk_i32  cx = (lay.tiles[t].x0 + lay.tiles[t].x1) / 2;
        pk_i32  cy = lay.tiles[t].y0 + lay.icon_y + Px (Unit (&lay), G_DISK_H / 2);

        disk[t] = Rect (cx - dw / 2, cy - dh / 2, cx - dw / 2 + dw, cy - dh / 2 + dh);
      }

      {
        size_t  same_mac = 0;
        size_t  same_android = 0;

        for (y = 0; y < dh; y++) {
          for (x = 0; x < dw; x++) {
            pk_u32  p = plain[(disk[2].y0 + y) * w + disk[2].x0 + x];

            same_mac     += (plain[(disk[0].y0 + y) * w + disk[0].x0 + x] == p);
            same_android += (plain[(disk[1].y0 + y) * w + disk[1].x0 + x] == p);
          }
        }

        CHECK (same_mac == (size_t)dw * dh);
        CHECK ((PK_ANDROID_MARK == PK_ANDROID_NONE) == (same_android == (size_t)dw * dh));
      }

      // Rejected files leave the face plain: the picker then passes no mark.
      size = make_mark (file, 40, 48, 0);
      file[0] = 'X';
      CHECK (pk_mark_parse (file, size, &m) == 0);

      // A good mark: a disc. Also a full square and the largest noise mask,
      // which must stay inside the disk as well.
      for (k = 0; k < 3; k++) {
        size = (k == 0) ? make_mark (file, 40, 48, 0) : (k == 1) ? make_mark (file, 64, 64, 1) : make_mark (file, 255, 256, 2);
        CHECK (pk_mark_parse (file, size, &m) == 1);
        s.mac_mark = &m;
        marked     = render (w, h, &s, &lay);
        changed    = frame_diff (plain, marked, w, h, &box);
        CHECK (changed > 200);
        CHECK (box.x0 >= disk[0].x0 && box.x1 <= disk[0].x1 && box.y0 >= disk[0].y0 && box.y1 <= disk[0].y1);
        free (marked);
      }

      // A mark that did not come from pk_mark_parse and is out of range is
      // not drawn.
      {
        pk_mark  bad = { NULL, 40, 48 };

        s.mac_mark = &bad;
        marked     = render (w, h, &s, &lay);
        CHECK (frame_diff (plain, marked, w, h, &box) == 0);
        free (marked);
        bad.alpha  = file + 16;
        bad.w      = PK_MARK_MAX_DIM + 1;
        marked     = render (w, h, &s, &lay);
        CHECK (frame_diff (plain, marked, w, h, &box) == 0);
        free (marked);
        bad.w      = 0;
        marked     = render (w, h, &s, &lay);
        CHECK (frame_diff (plain, marked, w, h, &box) == 0);
        free (marked);
      }

      free (plain);
    }
  }

  groups++;
}

static void
test_boot_mark (void)
{
  static pk_u8  mask[196 * 160];
  pk_mark       mark = { mask, 160, 196 };
  pk_boot_mark  box;
  int           r, x, y, px, py;

  for (y = 2; y < 194; y++) {
    for (x = 2; x < 158; x++) {
      mask[y * 160 + x] = (pk_u8)(x < 80 ? 255 : 20);
    }
  }

  CHECK (!pk_boot_mark_layout (0, 90, 1680, 2520, &box));
  CHECK (!pk_boot_mark_layout (&mark, 90, 1680, 2520, 0));
  CHECK (!pk_boot_mark_layout (&mark, 90, 195, 160, &box));
  CHECK (!pk_boot_mark_layout (&mark, 0, 160, 195, &box));
  CHECK (!pk_boot_mark_layout (&mark, 0, 160, 0xffffffffu, &box));
  for (r = 0; r < 360; r += 90) {
    CHECK (pk_boot_mark_layout (&mark, r, 1680, 2520, &box));
    CHECK (pk_boot_mark_alpha (&mark, &box, -1, 0) == 0);
    CHECK (pk_boot_mark_alpha (&mark, &box, 0, box.h) == 0);
    if ((r == 90) || (r == 270)) {
      CHECK ((box.w == 152) && (box.h == 185));
      CHECK ((box.dst.x1 - box.dst.x0 == 185) && (box.dst.y1 - box.dst.y0 == 152));
      for (y = 0; y < box.h; y++) {
        for (x = 0; x < box.w; x++) {
          pkm_rotate_point (r, box.w, box.h, x, y, &px, &py);
          px += box.dst.x0;
          py += box.dst.y0;
          CHECK ((r == 90 ? py : 2519 - py) == 1181 + x);
          CHECK ((r == 90 ? 1679 - px : px) == 748 + y);
          CHECK (pk_boot_mark_alpha (&mark, &box, x, y) == (x < 76 ? 255 : 20));
        }
      }
    } else {
      CHECK ((box.w == 160) && (box.h == 196));
      CHECK ((box.dst.x0 == 760) && (box.dst.y0 == 1162));
    }

    CHECK (pk_boot_mark_layout (&mark, r, 1024, 768, &box));
    CHECK ((box.w == 160) && (box.h == 196));
    for (y = 0; y < box.h; y++) {
      for (x = 0; x < box.w; x++) {
        CHECK (pk_boot_mark_alpha (&mark, &box, x, y) == mask[y * 160 + x]);
      }
    }
  }

  // The central sample straddles two rows with equal weights.
  memset (mask + 98 * 160 + 2, 0, 156);
  CHECK (pk_boot_mark_layout (&mark, 90, 1680, 2520, &box));
  CHECK (pk_boot_mark_alpha (&mark, &box, 20, 92) == 128);
  mask[159] = 1;
  CHECK (pk_boot_mark_layout (&mark, 90, 1680, 2520, &box));
  CHECK ((box.w == 160) && (box.h == 196));
  CHECK ((box.dst.x0 == 742) && (box.dst.y0 == 1180));
  CHECK (pk_boot_mark_alpha (&mark, &box, 159, 0) == 1);
  mark.w = 0;
  CHECK (!pk_boot_mark_layout (&mark, 90, 1680, 2520, &box));
  groups++;
}

int
main (void)
{
  test_isqrt ();
  test_angle ();
  test_same_path ();
  test_options ();
  test_build ();
  test_layout ();
  test_fit_text ();
  test_rotate ();
  test_draw ();
  test_mark ();
  test_boot_mark ();
  printf ("%d groups passed\n", groups);
  return 0;
}
