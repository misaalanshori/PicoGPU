/* Procedures for `picogpu-sim vm`. The simulator starts them through the host
 * SDK and compares what they do with what it expects.
 */
#include <float>
#include <picogpu>

/* ---- arguments, results, language ---- */
public add3(a, b, c)
    return a * 100 + b * 10 + c

public eight(a, b, c, d, e, f, g, h)
    return a - b + c - d + e - f + g - h

new counter
public count()
    return ++counter

/* Takes a little longer with every step of n, to end at any point of a slice. */
public count_after(n)
{
    for (new i = 0; i < n / 8; i++) {}
    if (n & 1) min(1, 2)
    if (n & 2) max(1, 2)
    if (n & 4) clamp(1, 2, 3)
    return ++counter
}

main()
    return 4242

count_args({Float,Fixed,_}:...)
{
    new s = numargs() * 1000
    for (new i = 0; i < numargs(); i++) s += getarg(i)
    return s
}
sum(const values[], n)
{
    new s = 0
    for (new i = 0; i < n; i++) s += values[i]
    return s
}
public language()
{
    // Returns 0, or the number of the first check that fails.
    new const table[5] = [ 5, 4, 3, 2, 1 ]
    if (sum(table, sizeof table) != 15)             return 1
    if (count_args(7, 8, 9) != 3024)                return 2
    if (min(3, -4) != -4 || max(3, -4) != 3)        return 3
    if (clamp(50, 0, 10) != 10)                     return 4
    new n = -17
    if (n / 5 != -4 || n % 5 != 3)                  return 5   // Pawn rounds down
    new r = random(100)
    if (r < 0 || r >= 100)                          return 6
    if (toupper('q') != 'Q' || tolower('Q') != 'q') return 7
    switch (table[2])
    {
        case 1, 2: return 8
        case 3:    r = 0
        default:   return 9
    }
    if (funcidx("add3") < 0 || funcidx("nope") >= 0) return 10
    return 0
}

public strings()
{
    new a[40], b{40}, c[8]
    strformat(a, sizeof a, false, "%d|%5d|%05d|%x|%c|%%|%s", -12, 42, -42, 0xBEEF, 'z', "str")
    if (strcmp(a, "-12|   42|-0042|beef|z|%|str") != 0) return 1
    strformat(b, _, true, "%s and %4s", ''unpacked'', "ab")
    if (strcmp(b, "unpacked and   ab") != 0)        return 2
    if (strlen(b) != 17 || strlen("") != 0)         return 3
    strcopy(a, "abc")
    strcat(a, "defgh")
    if (strcmp(a, ''abcdefgh'') != 0)               return 4
    strformat(c, sizeof c, false, "0123456789")     // cut off, not overrun
    if (strcmp(c, "0123456") != 0)                  return 5
    if (strcmp("abc", "abd") >= 0)                  return 6
    strformat(a, _, false, "%f %.0f %.3f %8.2f", 3.14159, 2.5, -0.0625, 100.0)
    if (strcmp(a, "3.14 3 -0.063   100.00") != 0)   return 7
    return 0
}

bool: near(Float: a, Float: b)
    return floatabs(a - b) < 0.0001

public floats()
{
    if (!near(floatsin(30.0, degrees), 0.5))        return 1
    if (!near(floatcos(0.0), 1.0))                  return 2
    if (!near(floatsqroot(2.0), 1.414214))          return 3
    if (!near(floatpower(2.0, 0.5), 1.414214))      return 4
    if (!near(floatlog(1000.0), 3.0))               return 5
    if (floatround(-2.5) != -2 || floatround(2.5, floatround_unbiased) != 2) return 6
    if (floatround(-2.1, floatround_floor) != -3 || floatround(-2.9, floatround_tozero) != -2) return 7
    if (!near(1.5 * 3 - 7 / 2.0, 1.0))              return 8
    if (!near(strfloat("-12.25"), -12.25))          return 9
    if (!(1.0 < 2.0) || 1.0 >= 2.0)                 return 10
    if (!near(floattan(45.0, degrees), 1.0))        return 11
    return 0
}

/* ---- comparisons: fails if pawnc.py lets the compiler optimise too much ---- */
id(x) return x
public conditions()
{
    new bad = 0, n = 0
    for (new k = 0; k < 25; k++)
    {
        new a = k % 5 - 2, b = k / 5 - 2
        new t = 0, w = 0
        if (id(a) != -1 || id(b) != 1) t = 1; w = 1; if (id(a) == -1) if (id(b) == 1) w = 0; if (t != w) bad |= 1
        t = 0; if (id(a) == -1 || id(b) == 1) t = 1; w = 0; if (id(a) == -1) w = 1; if (id(b) == 1) w = 1; if (t != w) bad |= 2
        t = 0; if (id(a) < -1 || id(b) > 1) t = 1; w = 0; if (id(a) < -1) w = 1; if (id(b) > 1) w = 1; if (t != w) bad |= 4
        t = 0; if (id(a) <= -1 || id(b) >= 1) t = 1; w = 0; if (id(a) <= -1) w = 1; if (id(b) >= 1) w = 1; if (t != w) bad |= 8
        t = 0; if (id(a) != -1 && id(b) != 1) t = 1; w = 0; if (id(a) != -1) if (id(b) != 1) w = 1; if (t != w) bad |= 16
        t = 0; if (id(a) == -1 && id(b) == 1) t = 1; w = 0; if (id(a) == -1) if (id(b) == 1) w = 1; if (t != w) bad |= 32
        t = 0; if (id(a) < 1 && id(b) > -1) t = 1; w = 0; if (id(a) < 1) if (id(b) > -1) w = 1; if (t != w) bad |= 64
        t = (id(a) != -1 || id(b) != 1); w = 1; if (id(a) == -1) if (id(b) == 1) w = 0; if (t != w) bad |= 128
        t = (id(a) < 1 && id(b) > -1); w = 0; if (id(a) < 1) if (id(b) > -1) w = 1; if (t != w) bad |= 256
        t = 0; if (id(a) != -1 || id(b) != 1 || id(n) != 7) t = 1; w = 1; if (id(a) == -1) if (id(b) == 1) if (id(n) == 7) w = 0; if (t != w) bad |= 512
        t = 0; while (id(a) != -1 || id(b) != 1) { t = 1; break; } w = 1; if (id(a) == -1) if (id(b) == 1) w = 0; if (t != w) bad |= 1024
        t = (id(a) != -1 || id(b) != 1) ? 5 : 6; w = 5; if (id(a) == -1) if (id(b) == 1) w = 6; if (t != w) bad |= 2048
        t = 0; if (!(id(a) != -1 || id(b) != 1)) t = 1; w = 0; if (id(a) == -1) if (id(b) == 1) w = 1; if (t != w) bad |= 4096
        n++
    }
    return bad
}

/* ---- drawing: must give the same picture as vm_reference() in hooks.cpp ---- */
new const g_star[5][2] = [ [ 200, 20 ], [ 230, 90 ], [ 170, 45 ], [ 230, 45 ], [ 170, 90 ] ]
new const g_sprite{32} = { 0xe0, 0x1c, 0x03, 0xff, 0x1c, 0x03, 0xff, 0xe0, 0x03, 0xff, 0xe0, 0x1c, 0xff, 0xe0, 0x1c, 0x03,
                           0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f, 0xf0 }

public shapes()
{
    ClearScreen()
    FillScreen(0x25)
    DrawPixel(5, 5, 0xff)
    DrawLine(0, 0, 319, 100, 3, 0xe0)
    DrawLineDashed(0, 170, 300, 120, 6, 3, 0x1c)
    DrawRect(10, 10, 50, 30, 2, 0xfc)
    FillRect(70, 10, 40, 30, 0x1f)
    DrawRoundRect(10, 50, 50, 30, 8, 2, 0xe3)
    FillRoundRect(70, 50, 40, 30, 10, 0x93)
    DrawCircle(140, 40, 25, 3, 0xff)
    FillCircle(140, 100, 20, 0x8c)
    DrawEllipse(40, 120, 30, 15, 2, 0x7c)
    FillEllipse(100, 130, 25, 12, 0xf0)
    DrawArc(180, 130, 25, 20, 250, 3, 0xfc)
    DrawTriangle(220, 100, 260, 160, 200, 150, 0xff)
    FillTriangle(270, 100, 310, 160, 250, 150, 0x4a)
    FillPolygon(g_star, 0xdb)
    BezierQuad(0, 100, 100, 10, 200, 170, 24, 0x3f)
    BezierCubic(0, 60, 100, 170, 200, 0, 319, 120, 32, 0xc3)
    GradientRect(240, 5, 60, 30, 0xe0, 0x03, 1)
    GradientTriangle(300, 40, 0xe0, 319, 90, 0x1c, 270, 90, 0x03)
    FloodFill(90, 25, 0x6d)
    RenderText(20, 150, 0, 0xffff, 1, "Score %d%% %s", 1234, "ok")
    RenderText(20, 160, 0, 0xffff, 2, "%04x", 0xAB)
}

public blits()
{
    UploadVram(100, g_sprite, 32)
    VramWrite(400, 0x04030201)
    if (VramRead(400) != 0x04030201) return 1
    if (VramFind("asset") != 0) return 2
    if (VramFind("nothing") != -1) return 3
    DrawVramSprite(150, 5, 4, 4, 100)
    DrawVramSprite(156, 5, 4, 4, 100, sprite_rot_90 + sprite_flip_h)
    BlitSprite(162, 5, 4, 4, g_sprite)
    PushClipRect(0, 0, 160, 90)
    FillRect(100, 60, 200, 60, 0x55)
    PopClipRect()
    SetBlendMode(blend_xor)
    FillRect(120, 70, 30, 30, 0xff)
    SetBlendMode(blend_overwrite)
    SetChromaKey(0xff)
    EnableTransparency(true)
    DrawVramSprite(168, 5, 4, 4, 100)
    EnableTransparency(false)
    CopyRegion(0, 0, 40, 40, 200, 110)
    CaptureRegion(10, 10, 16, 16, 1000)
    DrawVramSprite(290, 10, 16, 16, 1000)
    ReplaceColor(0x55, 0x99)
    ScrollScreen(3, -2, true, 0)
    return 0
}

public leaky_state()
{
    // Leaves everything set. Neither the host nor the next run may notice.
    PushClipRect(0, 0, 10, 10)
    SetBlendMode(blend_xor)
    SetDitherMode(dither_bayer4)
    SetChromaKey(0x25)
    EnableTransparency(true)
}

public show(color)
{
    FillScreen(color)
    SwapBuffers()
}

public show_name()
{
    FillScreen(0)
    SwapBuffers()
}

/* ---- animation ---- */
new ticks, position, speed = 3
public set_speed(value)
    speed = value

public tick()
{
    ticks++
    position = (position + speed) % 1000
    VramWrite(0, ticks)
    VramWrite(4, position)
    FillScreen(0x02)
    for (new i = 0; i < 5; i++)
    {
        new y = 90 + floatround(floatsin(float(ticks * 6 + i * 40), degrees) * 50.0)
        FillCircle(40 + i * 60, y, 10, 0xe0 | i * 7)
    }
    RenderText(4, 4, 0, 0xffff, 1, "%d", ticks)
    SwapBuffers()
}

public background()  { FillScreen(0x03); }
public overlay()     { FillRect(10, 10, 20, 20, 0xe0); }
public vram_ticks()  { VramWrite(8, VramRead(8) + 1); }

/* ---- long and misbehaving ---- */
public work(loops)
{
    new x = 1
    for (new i = 0; i < loops; i++) x = x * 1103515245 + 12345
    VramWrite(12, x)
    return 77
}
public draw_work(loops)
{
    for (new i = 0; i < loops; i++) FillRect(i % 200, 20, 60, 60, i & 0xff)
    return 78
}
public nap(ms)
{
    new t = TimeMs()
    sleep ms
    return TimeMs() - t
}
public frames(n)
{
    new t = VblankCount()
    for (new i = 0; i < n; i++) { FillScreen(i); SwapBuffers(); WaitVblank(); }
    return VblankCount() - t
}
public runaway()     { for (;;) {} }
public runaway_draw(){ for (;;) DrawPixel(1, 1, 1); }
public forever()     { for (;;) { VramWrite(16, VramRead(16) + 1); WaitVblank(); } }
recurse(n)           return recurse(n + 1) + 1
public deep()        return recurse(0)
public bad_index(i)  { new a[4]; a[i] = 1; return a[0]; }
public divide(n)     return 1000 / n
public bad_format()  { RenderText(0, 0, 0, 0, 1, "%d %d", 5); }
poke({Float,Fixed,_}:...) setarg(0, 1000000, 123)
public bad_setarg()  { poke(1); }
/* Out-of-range elements of an array whose size the function does not know: the
 * interpreter does not catch these, the memory protection does. */
set_ref(&x)          x = 5
get_ref(&x)          return x
store_ref(a[], i)    set_ref(a[i])
fetch_ref(a[], i)    return get_ref(a[i])
store_index(a[], i)  a[i] = 5
public ref_write(i)  { new a[4]; store_ref(a, i); return a[0]; }
public ref_read(i)   { new a[4]; return fetch_ref(a, i); }
public idx_write(i)  { new a[4]; store_index(a, i); return a[0]; }
public bad_vram()    { VramWrite(-4, 1); }
public bad_blit()    { BlitSprite(0, 0, 32, 32, g_sprite); }
public bad_blit2()   { BlitSprite(0, 0, 32, 32, g_sprite, 256); }
public bad_string()  { new a[4] = [ 'a', 'b', 'c', 'd' ]; return strlen(a); }
public bad_copy()    { new a[4]; strcopy(a, "a much longer text than fits", 5000); }
public hello()       { Log("hello from %s, %d", "Pawn", 7); }
