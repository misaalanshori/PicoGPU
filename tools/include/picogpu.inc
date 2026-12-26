/* PicoGPU functions for Pawn scripts.
 *
 * Drawing functions take their arguments in the same order as the host SDK
 * functions of the same name (DrawLine = gpu_line) and return 0, or the GPU
 * error code the host would get. They draw into the back buffer; call
 * SwapBuffers when the picture is complete.
 *
 * A procedure starts with its own drawing state: no clip rectangle, overwrite
 * blending, no dithering, transparency off. Nothing it sets affects the host.
 *
 * <core> is included automatically, <float> on request. Of <core>, the
 * property functions do not exist on the GPU; <string>, <time>, <console> and
 * <file> do not either.
 */
#if defined _picogpu_included
  #endinput
#endif
#define _picogpu_included
#pragma library PicoGPU

const                           // DrawVramSprite: one rotation plus any flips
{
  sprite_plain = 0x00,
  sprite_rot_90 = 0x01,
  sprite_rot_180 = 0x02,
  sprite_rot_270 = 0x03,
  sprite_flip_h = 0x04,
  sprite_flip_v = 0x08,
  sprite_one_color = 0x10,      // paint the sprite in `color`
}
const blend: { blend_overwrite = 0, blend_xor, blend_or, blend_and }
const dither: { dither_none = 0, dither_bayer2, dither_bayer4 }

/* ---- screen ---- */
native ScreenWidth();
native ScreenHeight();
native Rgb(red, green, blue);           // 0-255 each -> colour for this profile
native ClearScreen();                   // black
native FillScreen(color);
native SwapBuffers();                   // show the back buffer at the next VBLANK
native CopyRegion(src_x, src_y, w, h, dst_x, dst_y, flags=0);
native ScrollScreen(dx, dy, bool:wrap=false, color=0);
native ReplaceColor(old_color, new_color);

/* ---- shapes ---- */
native DrawPixel(x, y, color);
native DrawLine(x0, y0, x1, y1, thickness, color);
native DrawLineDashed(x0, y0, x1, y1, dash_on, dash_off, color);
native DrawRect(x, y, w, h, border, color);
native FillRect(x, y, w, h, color);
native DrawRoundRect(x, y, w, h, radius, border, color);
native FillRoundRect(x, y, w, h, radius, color);
native DrawCircle(x, y, r, border, color);
native FillCircle(x, y, r, color);
native DrawEllipse(x, y, rx, ry, border, color);
native FillEllipse(x, y, rx, ry, color);
native DrawArc(x, y, r, start_deg, end_deg, border, color);
native DrawTriangle(x0, y0, x1, y1, x2, y2, color);
native FillTriangle(x0, y0, x1, y1, x2, y2, color);
native FillPolygon(const points[][2], color, count=sizeof points);  // 3-64 corners
native FloodFill(x, y, color);
native BezierQuad(x0, y0, cx, cy, x1, y1, steps, color);
native BezierCubic(x0, y0, cx0, cy0, cx1, cy1, x1, y1, steps, color);
native GradientRect(x, y, w, h, color0, color1, direction);
native GradientTriangle(x0, y0, color0, x1, y1, color1, x2, y2, color2);

/* ---- text ----
 * Format codes: %d %x %c %s %f %%, with an optional width and precision such as
 * %5d, %04x or %.2f. The result is cut off after 127 characters.
 */
native RenderText(x, y, font, color, scale, const format[], {Float,Fixed,_}:...);
native strformat(dest[], size=sizeof dest, bool:pack=false, const format[], {Float,Fixed,_}:...);
native strlen(const string[]);
native strcmp(const string1[], const string2[]);
native strcopy(dest[], const source[], size=sizeof dest);
native strcat(dest[], const source[], size=sizeof dest);
native Log(const format[], {Float,Fixed,_}:...);     // to the GPU's USB serial port

/* ---- sprites and video memory ---- */
native DrawVramSprite(x, y, w, h, offset, flags=sprite_plain, color=0);
native BlitSprite(x, y, w, h, const pixels{}, cells=sizeof pixels);  // up to 1024 bytes
native DrawTilemap(tiles, map, tile_w, tile_h, cols, rows, scroll_x, scroll_y);
native Draw9Patch(offset, w, h, corner_w, corner_h, dst_x, dst_y, dst_w, dst_h);
native CaptureRegion(x, y, w, h, offset);
native ExecDisplayList(slot);
native UploadVram(offset, const data{}, bytes);
native VramFind(const name[]);          // offset of a named slot, -1 if there is none
native VramRead(offset);                // one 32-bit value, as the host uploaded it
native VramWrite(offset, value);

/* ---- drawing state, reset at the start of every procedure ---- */
native PushClipRect(x, y, w, h);
native PopClipRect();
native SetChromaKey(color);
native EnableTransparency(bool:enable);
native SetBlendMode(blend:mode);
native SetDitherMode(dither:mode);

/* ---- time ---- */
native WaitVblank();                    // continue at the next display refresh
native VblankCount();                   // display refreshes since power-up
native TimeMs();                        // milliseconds since power-up
