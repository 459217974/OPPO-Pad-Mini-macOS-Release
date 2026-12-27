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
  CHECK (m.button_entry[0] == 2 && s.buttons[0].kind == PK_BUTTON_RESTART);
  CHECK (m.button_entry[1] == 3 && s.buttons[1].kind == PK_BUTTON_SHUTDOWN);
  CHECK (m.button_entry[2] == 6 && s.buttons[2].kind == PK_BUTTON_MENU);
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
  static const pk_i32  sizes[][2] = { { 1680, 2520 }, { 2520, 1680 }, { 1080, 1920 }, { 1920, 1080 }, { 800, 1280 } };
  size_t               k;
  pk_u32               t;
  pk_u32               b;
  pk_layout            lay;

  for (k = 0; k < sizeof (sizes) / sizeof (sizes[0]); k++) {
    pk_i32  w = sizes[k][0];
    pk_i32  h = sizes[k][1];

    for (t = 1; t <= PK_MAX_TILES; t++) {
      for (b = 0; b <= 3; b++) {
        pk_u32  i;

        CHECK (pk_layout_compute (&lay, w, h, t, b));
        CHECK (lay.portrait == (h > w));
        for (i = 0; i < t; i++) {
          CHECK (rect_inside (&lay.tiles[i], w, h));
          CHECK (i == 0 || lay.tiles[i].x0 >= lay.tiles[i - 1].x1);
          CHECK (lay.tiles[i].x1 - lay.tiles[i].x0 > lay.icon);
        }

        // Rows from top to bottom: notice, tiles, start button and ring, status, buttons, hint.
        CHECK (lay.notice_base < lay.tiles[0].y0);
        CHECK (lay.tiles[0].y1 <= lay.go_cy - lay.ring_r - lay.ring_t);
        CHECK (lay.go_cy + lay.ring_r + lay.ring_t < lay.status_base - gPkFontStatus.ascent);
        for (i = 0; i < b; i++) {
          CHECK (rect_inside (&lay.buttons[i], w, h));
          CHECK (lay.status_base + gPkFontStatus.descent <= lay.buttons[i].y0);
          CHECK (lay.buttons[i].y1 < lay.button_label_base - gPkFontSmall.ascent);
          CHECK (i == 0 || lay.buttons[i].x0 > lay.buttons[i - 1].x1);
        }

        CHECK (lay.button_label_base + gPkFontSmall.descent < lay.hint_base - gPkFontSmall.ascent);
        CHECK (lay.hint_base + gPkFontSmall.descent <= h);
      }
    }
  }

  // Text sizes are fixed: a short landscape canvas falls back to the text menu.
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
    snprintf (s.status, sizeof (s.status), "Starting Macintosh HD in 3 s");
    a              = render (w, h, &s, &lay);

    // The focused tile carries the highlight: brighter than the same box of the other tile.
    {
      pk_rect  t0 = { lay.tiles[0].x0 + 4, lay.tiles[0].y1 - 12, lay.tiles[0].x1 - 4, lay.tiles[0].y1 - 4 };
      pk_rect  t1 = { lay.tiles[1].x0 + 4, lay.tiles[1].y1 - 12, lay.tiles[1].x1 - 4, lay.tiles[1].y1 - 4 };

      CHECK (luma (a, w, &t0) > luma (a, w, &t1) + 20);
    }

    // A countdown tick changes pixels only inside pk_countdown_rect, which is
    // all the picker copies to the screen on a tick.
    s.remaining_ms = 1100;
    snprintf (s.status, sizeof (s.status), "Starting Macintosh HD in 2 s");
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

    // Moving the focus changes nothing above the content rectangle.
    s.focus        = 3;
    s.remaining_ms = -1;
    b              = render (w, h, &s, &lay);
    for (y = 0; y < lay.content.y0; y++) {
      CHECK (memcmp (&a[y * w], &b[y * w], (size_t)w * sizeof (pk_u32)) == 0);
    }

    free (a);
    free (b);
  }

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
  printf ("%d groups passed\n", groups);
  return 0;
}
