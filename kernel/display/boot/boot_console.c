#include <display/boot/boot_console.h>
#include <display/framebuffer.h>
#include <display/fonts/font8x8.h>
#include <utilities/string.h>

#define FONT_SCALE 2
#define CELL_W (FONT_GLYPH_W * FONT_SCALE)
#define CELL_H (FONT_GLYPH_H * FONT_SCALE + 2)

#define CONSOLE_FG 0x00DDDDDDu
#define CONSOLE_BG 0x00000000u

static u32 cursor_x;
static u32 cursor_y;

static int enabled;
static int presenting;

static void draw_glyph(char c, u32 x, u32 y) {
  if ((u8)c < FONT_FIRST || (u8)c > FONT_LAST)
    c = '?';

  const u8 *glyph = font8x8[c - FONT_FIRST];

  u8 *fb = (u8 *)framebuffer_buffer();
  u32 pitch = framebuffer_pitch();

  for (u32 gy = 0; gy < FONT_GLYPH_H; gy++) {
    for (u32 gx = 0; gx < FONT_GLYPH_W; gx++) {
      u32 color = (glyph[gy] & (1u << gx))
                    ? CONSOLE_FG
                    : CONSOLE_BG;

      for (u32 sy = 0; sy < FONT_SCALE; sy++) {
        u32 *row = (u32 *)(fb +
            (y + gy * FONT_SCALE + sy) * pitch);

        for (u32 sx = 0; sx < FONT_SCALE; sx++) {
          row[x + gx * FONT_SCALE + sx] = color;
        }
      }
    }
  }

  framebuffer_mark_damage(x, y, CELL_W,
                          FONT_GLYPH_H * FONT_SCALE);
}

static void scroll(void) {
  u8 *fb = (u8 *)framebuffer_buffer();

  u32 pitch = framebuffer_pitch();
  u32 height = framebuffer_height();
  u32 width = framebuffer_width();

  usize offset = (usize)pitch * CELL_H;
  usize remaining = (usize)pitch * (height - CELL_H);

  memmove(fb, fb + offset, remaining);

  // Black background.
  memset(fb + remaining, 0, offset);

  framebuffer_mark_damage(0, 0, width, height);
}

static void present(void) {
  if (presenting)
    return;

  presenting = 1;
  framebuffer_present();
  presenting = 0;
}

static void newline(void) {
  cursor_x = 0;

  if (cursor_y + CELL_H * 2 <= framebuffer_height()) {
    cursor_y += CELL_H;
  } else {
    scroll();
  }

  present();
}

void boot_console_putchar(char c) {
  if (!enabled || presenting)
    return;

  if (c == '\r') {
    cursor_x = 0;
    return;
  }

  if (c == '\n') {
    newline();
    return;
  }

  if (cursor_x + CELL_W > framebuffer_width())
    newline();

  draw_glyph(c, cursor_x, cursor_y);

  cursor_x += CELL_W;
}

void boot_console_write(const char *str) {
  if (!str || !enabled)
    return;

  while (*str)
    boot_console_putchar(*str++);

  present();
}

void boot_console_init(void) {
  if (!framebuffer_buffer())
    return;

  if (framebuffer_width() < CELL_W ||
      framebuffer_height() < CELL_H)
    return;

  cursor_x = 0;
  cursor_y = 0;

  enabled = 1;

  framebuffer_clear(CONSOLE_BG);
  present();
}

void boot_console_disable(void) {
  enabled = 0;
}

int boot_console_active(void) {
  return enabled;
}
