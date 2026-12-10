/*
 * gui.c - PartMgr's graphical UI: drawn straight to the screen (GOP) through an off-screen buffer, with an
 * anti-aliased font (DejaVu Sans, font.h) at 1x or 2x for HiDPI panels, and a mouse/trackpad pointer when the
 * firmware offers one. Every click becomes the same key the text UI uses, so PartMgr.c has one set of logic.
 */
#include "ui.h"
#include "font.h"
#include "icons.h"

static EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop;
static UINT32 *Fb;                 /* back buffer, 0x00RRGGBB */
static UINT32 *Saved, *Dim;        /* the main screen as last drawn, and dimmed (under a dialog) */
static BOOLEAN DimOk;
static INTN SW, SH, S = 1;
static const FONT *FR, *FB;
static EFI_SIMPLE_POINTER_PROTOCOL *Sp;
static EFI_ABSOLUTE_POINTER_PROTOCOL *Ap;
static INTN Mx = -1, My = -1;
static BOOLEAN Btn;
static VIEW *Last;

/* theme */
typedef struct { UINT32 bg, panel, panel2, line, text, dim, dis, accent, selrow, red, green, yellow, orange, shadow, field, segtext; } PAL;
static const PAL Dark  = { 0x1C1C1E, 0x2C2C2E, 0x3A3A3C, 0x48484A, 0xF2F2F7, 0x98989D, 0x5C5C60, 0x0A84FF, 0x15406E, 0xFF453A, 0x32D74B, 0xFFD60A, 0xFF9F0A, 0x0A0A0B, 0x111113, 0x101010 };
static const PAL Light = { 0xF2F2F7, 0xFFFFFF, 0xE5E5EA, 0xD1D1D6, 0x1C1C1E, 0x6E6E73, 0xB0B0B5, 0x007AFF, 0xD3E5FF, 0xD70015, 0x248A3D, 0xA05A00, 0xFF9500, 0xB8B8BF, 0xF7F7F9, 0x101010 };
static PAL P;
#define C_BG     P.bg
#define C_PANEL  P.panel
#define C_PANEL2 P.panel2
#define C_LINE   P.line
#define C_TEXT   P.text
#define C_DIM    P.dim
#define C_ACCENT P.accent
#define C_SELROW P.selrow
#define C_RED    P.red
#define C_GREEN  P.green
#define C_YELLOW P.yellow
#define C_ORANGE P.orange

/* ---------------------------------------------------------------- hit regions */
typedef struct { INTN x, y, w, h; UINT16 scan; CHAR16 ch; UINT32 val; } HIT;
static HIT Hits[96]; static UINTN NHits;
static UINT32 ClickRow, ClickDisk;
static VOID Hit(INTN x, INTN y, INTN w, INTN h, UINT16 scan, CHAR16 ch, UINT32 val) {
    if (NHits < 96) { HIT *t = &Hits[NHits++]; t->x = x; t->y = y; t->w = w; t->h = h; t->scan = scan; t->ch = ch; t->val = val; }
}

/* ---------------------------------------------------------------- drawing */
static VOID Fill(INTN x, INTN y, INTN w, INTN h, UINT32 c) {
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > SW) w = SW - x; if (y + h > SH) h = SH - y;
    if (w <= 0 || h <= 0) return;
    for (INTN j = 0; j < h; j++) { UINT32 *p = Fb + (y + j) * SW + x; for (INTN i = 0; i < w; i++) p[i] = c; }
}
static UINT32 Mix(UINT32 a, UINT32 b, UINT32 t) {   /* t/255 of a over b */
    UINT32 r = (((a >> 16) & 255) * t + ((b >> 16) & 255) * (255 - t)) / 255;
    UINT32 g = (((a >> 8) & 255) * t + ((b >> 8) & 255) * (255 - t)) / 255;
    UINT32 bl = ((a & 255) * t + (b & 255) * (255 - t)) / 255;
    return (r << 16) | (g << 8) | bl;
}
static VOID Blend(INTN x, INTN y, UINT32 c, UINT32 t) { if (x >= 0 && y >= 0 && x < SW && y < SH) Fb[y * SW + x] = Mix(c, Fb[y * SW + x], t); }
static VOID Round(INTN x, INTN y, INTN w, INTN h, INTN r, UINT32 c) {
    if (r * 2 > h) r = h / 2; if (r * 2 > w) r = w / 2;
    Fill(x + r, y, w - 2 * r, h, c); Fill(x, y + r, r, h - 2 * r, c); Fill(x + w - r, y + r, r, h - 2 * r, c);
    for (INTN j = 0; j < r; j++) for (INTN i = 0; i < r; i++) {
        /* coverage of a pixel in a quarter circle, 4x4 supersampled */
        UINT32 in = 0;
        for (INTN sj = 0; sj < 4; sj++) for (INTN si = 0; si < 4; si++) {
            INTN dx = (r - i) * 8 - si * 2 - 1, dy = (r - j) * 8 - sj * 2 - 1;
            if (dx * dx + dy * dy <= r * r * 64) in++;
        }
        if (!in) continue;
        UINT32 t = in * 255 / 16;
        Blend(x + i, y + j, c, t); Blend(x + w - 1 - i, y + j, c, t); Blend(x + i, y + h - 1 - j, c, t); Blend(x + w - 1 - i, y + h - 1 - j, c, t);
    }
}
static VOID Frame(INTN x, INTN y, INTN w, INTN h, INTN t, UINT32 c) { Fill(x, y, w, t, c); Fill(x, y + h - t, w, t, c); Fill(x, y, t, h, c); Fill(x + w - t, y, t, h, c); }

static INTN TextW(const FONT *f, CHAR16 *s) { INTN w = 0; for (; *s; s++) w += (*s >= 32 && *s < 127) ? f->g[*s - 32].adv : f->g['?' - 32].adv; return w; }
static INTN Text(INTN x, INTN y, const FONT *f, CHAR16 *s, UINT32 c, INTN maxw) {
    INTN x0 = x, dots = maxw > 0 && TextW(f, s) > maxw ? TextW(f, L"...") : 0;
    for (; *s; s++) {
        CHAR16 ch = (*s >= 32 && *s < 127) ? *s : '?';
        const GLYPH *g = &f->g[ch - 32];
        if (dots && x - x0 + g->adv > maxw - dots) { Text(x, y, f, L"...", c, 0); return x - x0 + dots; }
        const unsigned char *b = f->bits + g->off;
        for (INTN j = 0; j < g->h; j++) for (INTN i = 0; i < g->w; i++) {
            UINTN k = j * g->w + i; UINT32 a = (b[k >> 1] >> ((k & 1) * 4)) & 15;
            if (a) Blend(x + g->x + i, y + g->y + j, c, a * 17);
        }
        x += g->adv;
    }
    return x - x0;
}
static VOID Icon(INTN x, INTN y, UINTN id, UINT32 c) {
    const ICONIMG *im = &(S == 2 ? Icons36 : Icons18)[id];
    for (INTN j = 0; j < im->n; j++) for (INTN i = 0; i < im->n; i++) {
        UINTN k = j * im->n + i; UINT32 a = (im->bits[k >> 1] >> ((k & 1) * 4)) & 15;
        if (a) Blend(x + i, y + j, c, a * 17);
    }
}
#define ICON (18 * S)
static VOID GHum(UINT64 b, CHAR16 *out) {
    static CHAR16 *u[] = { L"B", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB" };
    UINTN i = 0; UINT64 div = 1;
    while (i < 5 && b >= div * 1024) { div *= 1024; i++; }
    UINT64 t = (b * 10 + div / 2) / div;
    if (!i) SPrint(out, 64, L"%ld B", b); else SPrint(out, 64, L"%ld.%ld %s", t / 10, t % 10, u[i]);
}
static VOID TextR(INTN right, INTN y, const FONT *f, CHAR16 *s, UINT32 c) { Text(right - TextW(f, s), y, f, s, c, 0); }
static VOID TextC(INTN cx, INTN y, const FONT *f, CHAR16 *s, UINT32 c) { Text(cx - TextW(f, s) / 2, y, f, s, c, 0); }

static VOID Blit(INTN x, INTN y, INTN w, INTN h) {
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > SW) w = SW - x; if (y + h > SH) h = SH - y;
    if (w > 0 && h > 0) Gop->Blt(Gop, (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)Fb, EfiBltBufferToVideo, x, y, x, y, w, h, SW * 4);
}

/* ---------------------------------------------------------------- pointer */
static const char *Arrow[] = {
    "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ", "X.....X     ",
    "X......X    ", "X.......X   ", "X........X  ", "X.........X ", "X......XXXXX", "X...X..X    ", "X..XX..X    ",
    "X.X  X..X   ", "XX   X..X   ", "X     X..X  ", "      X..X  ", "       XX   " };
static VOID CursorDraw(BOOLEAN on) {
    if (Mx < 0 || (!Sp && !Ap)) return;
    INTN w = 12 * S, h = 19 * S;
    if (!on) { Blit(Mx, My, w, h); return; }
    UINT32 buf[24 * 38];
    for (INTN j = 0; j < h; j++) for (INTN i = 0; i < w; i++) {
        INTN x = Mx + i, y = My + j; char c = Arrow[j / S][i / S];
        UINT32 under = (x < SW && y < SH) ? Fb[y * SW + x] : 0;
        buf[j * w + i] = c == 'X' ? 0x000000 : c == '.' ? 0xFFFFFF : under;
    }
    INTN bw = Mx + w > SW ? SW - Mx : w, bh = My + h > SH ? SH - My : h;
    if (bw > 0 && bh > 0) Gop->Blt(Gop, (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)buf, EfiBltBufferToVideo, 0, 0, Mx, My, bw, bh, w * 4);
}
static VOID Present(VOID) { Blit(0, 0, SW, SH); CursorDraw(TRUE); }

/* ---------------------------------------------------------------- init */
BOOLEAN GuiInit(BOOLEAN wantPointer, UINT32 theme) {
    P = theme == THEME_LIGHT ? Light : Dark;
    EFI_GUID gg = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    if (EFI_ERROR(BS->HandleProtocol(ST->ConsoleOutHandle, &gg, (VOID **)&Gop)) &&
        EFI_ERROR(BS->LocateProtocol(&gg, NULL, (VOID **)&Gop))) return FALSE;
    if (!Gop || !Gop->Mode || !Gop->Mode->Info) return FALSE;
    SW = Gop->Mode->Info->HorizontalResolution; SH = Gop->Mode->Info->VerticalResolution;
    if (SW < 800 || SH < 560) return FALSE;
    S = (SW >= 1900 && SH >= 1150) ? 2 : 1;
    FR = S == 2 ? &Reg30 : &Reg15; FB = S == 2 ? &Bold30 : &Bold15;
    Fb = AllocatePool(SW * SH * 4); Saved = AllocatePool(SW * SH * 4); Dim = AllocatePool(SW * SH * 4);
    if (!Fb || !Saved || !Dim) return FALSE;
    SetMem(Saved, SW * SH * 4, 0);
    if (wantPointer) {
        EFI_GUID ag = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID, sg = EFI_SIMPLE_POINTER_PROTOCOL_GUID;
        if (EFI_ERROR(BS->HandleProtocol(ST->ConsoleInHandle, &ag, (VOID **)&Ap))) { Ap = NULL; BS->LocateProtocol(&ag, NULL, (VOID **)&Ap); }
        if (EFI_ERROR(BS->HandleProtocol(ST->ConsoleInHandle, &sg, (VOID **)&Sp))) { Sp = NULL; BS->LocateProtocol(&sg, NULL, (VOID **)&Sp); }
        if (Ap && (!Ap->Mode || Ap->Mode->AbsoluteMaxX <= Ap->Mode->AbsoluteMinX)) Ap = NULL;
        if (Ap) Ap->Reset(Ap, FALSE);
        if (Sp) Sp->Reset(Sp, FALSE);
        if (Ap || Sp) { Mx = SW / 2; My = SH / 2; }
    }
    ST->ConOut->EnableCursor(ST->ConOut, FALSE);
    return TRUE;
}
VOID GuiDone(VOID) {
    Fill(0, 0, SW, SH, 0); Blit(0, 0, SW, SH);
    if (Fb) FreePool(Fb); if (Saved) FreePool(Saved); if (Dim) FreePool(Dim);
    Fb = Saved = Dim = NULL;
}

/* ---------------------------------------------------------------- events */
static BOOLEAN Inside(HIT *h) { return Mx >= h->x && Mx < h->x + h->w && My >= h->y && My < h->y + h->h; }
/* drag state: the end of the selected partition, by its handle in the layout bar */
static BOOLEAN Drag; static UINT32 DragRow; static INTN DragX, DragXMin, DragXMax, BarX0, BarW; static UINT64 DragEnd, DragLim;
UINT64 GuiDragEnd(VOID) { return DragEnd; }
/* moving: the selected partition dragged along the bar (armed on a press, a move once the pointer travels) */
#define UI_BAR 0x7F06
#define UI_MGRAB 0x7F07
static BOOLEAN MvArm, MvOn; static UINT32 MvRow; static INTN MvX0; static UINT64 MvStart;
UINT64 GuiMoveStart(VOID) { return MvStart; }
static VOID MoveDragTo(INTN x) {
    VIEW *v = Last; VROW *w = &v->Row[MvRow];
    INT64 ds = (INT64)(x - MvX0) * (INT64)v->DiskSectors / (INT64)BarW;
    INT64 ns = (INT64)w->S + ds;
    UINT64 al = v->SectorBytes ? (1 << 20) / v->SectorBytes : 1;
    if (ns < (INT64)v->MoveLo) ns = (INT64)v->MoveLo;
    ns = (INT64)(((UINT64)ns + al / 2) / al * al);
    if (ns < (INT64)v->MoveLo) ns = (INT64)v->MoveLo;
    if (ns > (INT64)v->MoveHi) ns = (INT64)v->MoveHi;
    MvStart = (UINT64)ns;
}
static UINT64 XToSector(VIEW *v, INTN x) { return (UINT64)(x - BarX0) * v->DiskSectors / (UINT64)BarW; }

static VOID DragTo(INTN x) {
    if (x < DragXMin) x = DragXMin;
    if (x > DragXMax) x = DragXMax;
    DragX = x;
    VROW *w = &Last->Row[DragRow];
    UINT64 e = x >= DragXMax ? DragLim : XToSector(Last, x);
    UINT64 al = Last->SectorBytes ? (1 << 20) / Last->SectorBytes : 1;   /* whole MiB, as the resize will be */
    if (e < w->S) e = w->S;
    if (e < DragLim) e = w->S + (e - w->S + al) / al * al - 1;
    if (e > DragLim) e = DragLim;
    DragEnd = e;
}
static BOOLEAN PollPointer(EFI_INPUT_KEY *k) {
    BOOLEAN click = FALSE, release = FALSE, moved = FALSE, b = Btn; INTN ox = Mx, oy = My;
    if (Ap) {
        EFI_ABSOLUTE_POINTER_STATE st;
        if (!EFI_ERROR(Ap->GetState(Ap, &st))) {
            EFI_ABSOLUTE_POINTER_MODE *m = Ap->Mode;
            INTN nx = (INTN)((st.CurrentX - m->AbsoluteMinX) * (UINT64)(SW - 1) / (m->AbsoluteMaxX - m->AbsoluteMinX));
            INTN ny = (INTN)((st.CurrentY - m->AbsoluteMinY) * (UINT64)(SH - 1) / (m->AbsoluteMaxY - m->AbsoluteMinY));
            if (nx != Mx || ny != My) { Mx = nx; My = ny; moved = TRUE; }
            b = (st.ActiveButtons & 1) != 0;
        }
    }
    if (Sp) {
        EFI_SIMPLE_POINTER_STATE st;
        if (!EFI_ERROR(Sp->GetState(Sp, &st))) {
            INT64 rx = Sp->Mode->ResolutionX ? (INT64)Sp->Mode->ResolutionX : 8, ry = Sp->Mode->ResolutionY ? (INT64)Sp->Mode->ResolutionY : 8;
            INTN dx = (INTN)(st.RelativeMovementX * 6 * S / rx), dy = (INTN)(st.RelativeMovementY * 6 * S / ry);
            if (!dx && st.RelativeMovementX) dx = st.RelativeMovementX > 0 ? 1 : -1;
            if (!dy && st.RelativeMovementY) dy = st.RelativeMovementY > 0 ? 1 : -1;
            if (dx || dy) {
                Mx += dx; My += dy; moved = TRUE;
                if (Mx < 0) Mx = 0; if (My < 0) My = 0; if (Mx >= SW) Mx = SW - 1; if (My >= SH) My = SH - 1;
            }
            b = st.LeftButton;
        }
    }
    click = b && !Btn; release = !b && Btn; Btn = b;
    if (MvArm) {
        if (moved && !MvOn && (Mx - MvX0 > 4 * S || MvX0 - Mx > 4 * S)) MvOn = TRUE;
        if (MvOn && moved) { MoveDragTo(Mx); GuiDraw(Last); }
        if (release) {
            BOOLEAN was = MvOn; MvArm = MvOn = FALSE; ClickRow = MvRow;
            if (was) GuiDraw(Last);
            k->ScanCode = was ? UI_MOVE : UI_ROW; k->UnicodeChar = 0;
            return TRUE;
        }
        if (moved && !MvOn) { INTN cx = Mx, cy = My; Mx = ox; My = oy; CursorDraw(FALSE); Mx = cx; My = cy; CursorDraw(TRUE); }
        return FALSE;
    }
    if (Drag) {
        if (moved) { DragTo(Mx); GuiDraw(Last); }
        if (release) {
            Drag = FALSE; GuiDraw(Last);
            k->ScanCode = UI_DRAG; k->UnicodeChar = 0; ClickRow = DragRow;
            return TRUE;
        }
        return FALSE;
    }
    if (moved) {
        INTN cx = Mx, cy = My; Mx = ox; My = oy; CursorDraw(FALSE); Mx = cx; My = cy; CursorDraw(TRUE);
    }
    if (!click) return FALSE;
    for (UINTN i = NHits; i-- > 0;) if (Inside(&Hits[i])) {
        if (Hits[i].scan == UI_GRAB && Last) {
            /* start dragging the end of this partition: up to the next partition or the last usable sector */
            VIEW *v = Last; UINT32 r = Hits[i].val; VROW *w = &v->Row[r];
            DragLim = v->LastUsable;
            for (UINT32 q = r + 1; q < v->NRows; q++) if (!v->Row[q].Free) { DragLim = v->Row[q].S - 1; break; }
            DragRow = r; Drag = TRUE;
            DragXMin = BarX0 + (INTN)((w->S + 1) * (UINT64)BarW / v->DiskSectors) + 2 * S;
            DragXMax = BarX0 + (INTN)((DragLim + 1) * (UINT64)BarW / v->DiskSectors);
            DragTo(Mx); GuiDraw(Last);
            return FALSE;
        }
        if (Hits[i].scan == UI_MGRAB && Last) {       /* the move grip: moving starts at once */
            MvArm = MvOn = TRUE; MvRow = Hits[i].val; MvX0 = Mx; MvStart = Last->Row[MvRow].S; GuiDraw(Last);
            return FALSE;
        }
        if (Hits[i].scan == UI_BAR && Last && Hits[i].val == Last->Sel && Last->CanMove) {
            MvArm = TRUE; MvOn = FALSE; MvRow = Hits[i].val; MvX0 = Mx; MvStart = Last->Row[MvRow].S;   /* a click, or a move */
            return FALSE;
        }
        k->ScanCode = Hits[i].scan == UI_BAR ? UI_ROW : Hits[i].scan; k->UnicodeChar = Hits[i].ch;
        if (Hits[i].scan == UI_ROW || Hits[i].scan == UI_BAR) ClickRow = Hits[i].val;
        if (Hits[i].scan == UI_DISK) ClickDisk = Hits[i].val;
        return TRUE;
    }
    return FALSE;
}
EFI_INPUT_KEY GuiKey(VOID) {
    EFI_EVENT ev[3]; UINTN n = 0, idx; EFI_INPUT_KEY k;
    ev[n++] = ST->ConIn->WaitForKey;
    if (Sp) ev[n++] = Sp->WaitForInput;
    if (Ap) ev[n++] = Ap->WaitForInput;
    for (;;) {
        if (n > 1) {   /* some pointer drivers never signal: poll as well */
            EFI_EVENT tm; BS->CreateEvent(EVT_TIMER, 0, NULL, NULL, &tm); BS->SetTimer(tm, TimerRelative, 300000);
            EFI_EVENT all[4]; for (UINTN i = 0; i < n; i++) all[i] = ev[i];
            all[n] = tm; BS->WaitForEvent(n + 1, all, &idx); BS->CloseEvent(tm);
        } else BS->WaitForEvent(1, ev, &idx);
        if (!EFI_ERROR(ST->ConIn->ReadKeyStroke(ST->ConIn, &k))) return k;
        k.ScanCode = 0; k.UnicodeChar = 0;
        if (PollPointer(&k)) return k;
    }
}
UINT32 GuiClickRow(VOID) { return ClickRow; }
VOID GuiPointerInfo(CHAR16 *out, UINTN size) {
    if (Ap) SPrint(out, size, L"Pointer: absolute (touch/tablet), %ld..%ld x %ld..%ld", Ap->Mode->AbsoluteMinX, Ap->Mode->AbsoluteMaxX, Ap->Mode->AbsoluteMinY, Ap->Mode->AbsoluteMaxY);
    else if (Sp) SPrint(out, size, L"Pointer: mouse/trackpad, resolution %ld x %ld", Sp->Mode->ResolutionX, Sp->Mode->ResolutionY);
    else SPrint(out, size, L"Pointer: none found (keyboard only)");
    StrCat(out, Gop ? L"" : L"");
}
UINT32 GuiClickDisk(VOID) { return ClickDisk; }

/* ---------------------------------------------------------------- the main screen */
static UINT32 FsColor(CHAR16 *fs) {
    if (!fs || !fs[0]) return 0x636366;
    if (fs[0] == 'f' || (fs[0] == 'e' && fs[1] == 'x' && fs[2] == 'f')) return C_GREEN;
    if (fs[0] == 'n') return 0x64D2FF;
    if (fs[0] == 'e') return 0x5E5CE6;
    if (fs[0] == 'b' && fs[1] == 't') return C_ORANGE;
    if (fs[0] == 's') return C_RED;
    if (fs[0] == 'a' || fs[0] == 'h') return 0xBF5AF2;
    if (fs[0] == 'x') return 0x40C8E0;
    if (fs[0] == 'u' || fs[0] == '(') return 0x8E8E93;
    return 0xAC8E68;
}
static INTN BtnW(CHAR16 *label) { return TextW(FR, label) + 28 * S; }
static INTN IBtnW(CHAR16 *label) { return TextW(FR, label) + 28 * S + ICON + 7 * S; }
static VOID Button(INTN x, INTN y, INTN w, INTN h, CHAR16 *label, CHAR16 key, BOOLEAN on, BOOLEAN primary, INTN icon) {
    UINT32 bg = !on ? C_PANEL : primary ? C_ACCENT : C_PANEL2, fg = !on ? P.dis : primary ? 0xFFFFFF : C_TEXT;
    Round(x, y, w, h, 7 * S, bg);
    if (icon >= 0) {
        INTN tw = TextW(FR, label), cx = x + (w - (ICON + 7 * S + tw)) / 2;
        Icon(cx, y + (h - ICON) / 2, (UINTN)icon, fg);
        Text(cx + ICON + 7 * S, y + (h - FR->height) / 2, FR, label, fg, 0);
    } else TextC(x + w / 2, y + (h - FR->height) / 2, FR, label, fg);
    if (on) Hit(x, y, w, h, 0, key, 0);
}

static const UINT8 DiskIcon[] = { IC_DISK, IC_NVME, IC_HDD, IC_USB, IC_SD };
static const UINT8 CatIcon[] = { IC_CAT_DATA, IC_CAT_BOOT, IC_CAT_SWAP, IC_CAT_LOCK, IC_CAT_FREE, IC_CAT_UNKNOWN };

VOID GuiDraw(VIEW *v) {
    Last = v; NHits = 0;
    INTN m = 18 * S, lh = FR->height, y = 0;
    Fill(0, 0, SW, SH, C_BG);
    /* title */
    y = 14 * S;
    Icon(m, y, IC_HDD, C_ACCENT);
    Text(m + ICON + 8 * S, y, FB, L"Partition Manager", C_TEXT, 0);
    Text(m + ICON + 8 * S + TextW(FB, L"Partition Manager") + 10 * S, y, FR, L"OpenCore tool", C_DIM, 0);
    {
        INTN w = IBtnW(L"Quit"), h = lh + 10 * S, x = SW - m - w, by = y - 5 * S;
        Button(x, by, w, h, L"Quit", 'q', TRUE, FALSE, IC_QUIT);
        INTN w2 = IBtnW(L"Help"); Button(x - 8 * S - w2, by, w2, h, L"Help", 'h', TRUE, FALSE, IC_HELP);
    }
    y += lh + 16 * S;
    /* disk tabs */
    INTN x = m;
    for (UINT32 i = 0; i < v->NDisk; i++) {
        INTN w = TextW(FR, v->DiskTab[i]) + 40 * S + ICON, h = lh + 14 * S;
        if (x + w > SW - m) break;
        BOOLEAN cur = i == v->Cur;
        Round(x, y, w, h, h / 2, cur ? C_ACCENT : C_PANEL);
        Icon(x + 14 * S, y + (h - ICON) / 2, DiskIcon[v->DiskKind[i] < 5 ? v->DiskKind[i] : 0], cur ? 0xFFFFFF : C_DIM);
        Text(x + 20 * S + ICON, y + 7 * S, FR, v->DiskTab[i], cur ? 0xFFFFFF : C_DIM, 0);
        Hit(x, y, w, h, UI_DISK, 0, i);
        x += w + 8 * S;
    }
    y += lh + 14 * S + 10 * S;
    Text(m, y, FR, v->DiskLine, C_DIM, SW - 2 * m);
    y += lh + 10 * S;
    /* layout bar */
    INTN bx = m, bw = SW - 2 * m, bh = 54 * S, bary = y;
    BarX0 = bx + 3 * S; BarW = bw - 6 * S;
    Round(bx, y, bw, bh, 10 * S, C_PANEL);
    INTN sx0 = -1, sx1 = -1, hx = -1;
    for (UINT32 r = 0; r < v->NRows && v->DiskSectors; r++) {
        VROW *w = &v->Row[r];
        INTN x0 = BarX0 + (INTN)(w->S * (UINT64)BarW / v->DiskSectors), x1 = BarX0 + (INTN)((w->E + 1) * (UINT64)BarW / v->DiskSectors);
        if (x1 - x0 < 3 * S) x1 = x0 + 3 * S;
        BOOLEAN dragging = Drag && r == DragRow, moving = MvOn && r == MvRow;
        if (dragging) {
            Frame(x0 + S, y + 3 * S, x1 - x0 - 2 * S, bh - 6 * S, S, C_DIM);   /* where it was */
            x1 = DragX;
        }
        if (moving) {
            Frame(x0 + S, y + 3 * S, x1 - x0 - 2 * S, bh - 6 * S, S, C_DIM);
            INTN nx = BarX0 + (INTN)(MvStart * (UINT64)BarW / v->DiskSectors); x1 += nx - x0; x0 = nx;
        }
        if (!w->Free) {
            UINT32 fc = FsColor(w->Fs);
            Round(x0 + S, y + 3 * S, x1 - x0 - 2 * S, bh - 6 * S, 7 * S, fc);
            if (w->UsedPm != 0xFFFFFFFF && x1 - x0 > 12 * S && !dragging) {
                INTN uw = (INTN)((x1 - x0 - 2 * S) * (UINT64)w->UsedPm / 1000);
                if (uw > 4 * S) Round(x0 + S, y + 3 * S, uw, bh - 6 * S, 7 * S, Mix(0x000000, fc, 70));
            }
            CHAR16 lab[64], ns[32];
            if (dragging) GHum((DragEnd - w->S + 1) * v->SectorBytes, ns); else StrCpy(ns, w->Size);
            SPrint(lab, sizeof(lab), L"%s  %s", w->Fs[0] ? w->Fs : L"?", ns);
            if (TextW(FR, lab) + ICON + 20 * S > x1 - x0) StrCpy(lab, w->Fs[0] ? w->Fs : L"?");
            INTN lw = TextW(FR, lab) + ICON + 6 * S;
            if (lw + 14 * S <= x1 - x0) {
                INTN lx = (x0 + x1 - lw) / 2;
                Icon(lx, y + (bh - ICON) / 2, CatIcon[w->Cat < 6 ? w->Cat : 0], P.segtext);
                Text(lx + ICON + 6 * S, y + (bh - lh) / 2, FR, lab, P.segtext, 0);
            } else if (ICON + 8 * S <= x1 - x0) Icon((x0 + x1 - ICON) / 2, y + (bh - ICON) / 2, CatIcon[w->Cat < 6 ? w->Cat : 0], P.segtext);
        } else if (x1 - x0 > TextW(FR, L"free") + 12 * S) TextC((x0 + x1) / 2, y + (bh - lh) / 2, FR, L"free", C_DIM);
        Hit(x0, y, x1 - x0, bh, UI_BAR, 0, r);
        if (r == v->Sel) { sx0 = x0; sx1 = x1; if (!w->Free && v->CanResize && !MvOn) hx = x1; }
    }
    if (sx0 >= 0) Frame(sx0, y, sx1 - sx0, bh, 2 * S, C_TEXT);
    if (hx >= 0) {     /* the drag handle on the selected partition's end */
        INTN hw = 12 * S, hh = bh - 14 * S, hy = y + 7 * S, hxx = hx - hw / 2 - S;
        Round(hxx, hy, hw, hh, 5 * S, 0xFFFFFF); Frame(hxx, hy, hw, hh, S, 0x8E8E93);
        for (INTN k = -1; k <= 1; k++) Fill(hxx + 3 * S, hy + hh / 2 + k * 5 * S, hw - 6 * S, S, 0x8E8E93);
        Hit(hxx - 4 * S, y, hw + 8 * S, bh, UI_GRAB, 0, v->Sel);
    }
    if (sx0 >= 0 && v->CanMove && !Drag) {   /* the move grip: a tab under the selected partition, drag it sideways */
        INTN gw = ICON + 30 * S, gh = ICON + 10 * S, gx = (sx0 + sx1) / 2 - gw / 2, gy = y + bh - gh / 2;
        Round(gx + S, gy + 2 * S, gw, gh, gh / 2, P.shadow);
        Round(gx, gy, gw, gh, gh / 2, MvOn ? C_ACCENT : 0xFFFFFF); Frame(gx, gy, gw, gh, S, MvOn ? C_ACCENT : 0x8E8E93);
        Icon(gx + (gw - ICON) / 2, gy + (gh - ICON) / 2, IC_MOVE, MvOn ? 0xFFFFFF : 0x3A3A3C);
        Hit(gx - 2 * S, gy, gw + 4 * S, gh, UI_MGRAB, 0, v->Sel);
    }
    if (sx0 >= 0 && (v->CanMove || v->CanResize) && !Drag && !MvOn) {
        CHAR16 *hint = v->CanMove && v->CanResize ? L"Drag the tab under the partition to move it, the handle at its end to resize it"
                     : v->CanMove ? L"Drag the tab under the partition to move it" : L"Drag the handle at the partition's end to resize it";
        Text(SW - m - TextW(FR, hint), bary - lh - 10 * S, FR, hint, C_DIM, 0);
    }
    y += bh + 14 * S;
    /* toolbar */
    struct { CHAR16 *l; CHAR16 k; BOOLEAN on; INTN ic; } tb[] = {
        { L"New", 'n', v->CanEdit && v->OnFree, IC_NEW }, { L"Delete", 'd', v->CanEdit && v->OnPart, IC_DELETE },
        { L"Resize", 'r', v->CanEdit && v->OnPart, IC_RESIZE }, { L"Move", 'm', v->CanMove, IC_MOVE },
        { L"Format", 'f', v->CanEdit && v->OnPart, IC_FORMAT },
        { L"Type", 't', v->CanEdit && v->OnPart, IC_TYPE }, { L"Name", 'l', v->CanEdit && v->OnPart, IC_NAME },
        { L"Info", 'i', v->NRows > 0, IC_INFO }, { L"New GPT", 'g', TRUE, IC_GPT },
    };
    x = m; INTN th = lh + 16 * S;
    CHAR16 ap[40]; SPrint(ap, sizeof(ap), v->NPending ? L"Apply %d" : L"Apply", v->NPending);
    INTN wa = IBtnW(ap), wu = IBtnW(L"Undo");
    for (UINTN i = 0; i < sizeof(tb) / sizeof(tb[0]); i++) {
        INTN w = IBtnW(tb[i].l);
        if (x + w > SW - m - wa - wu - 24 * S) { w = BtnW(tb[i].l); if (x + w > SW - m - wa - wu - 24 * S) break; Button(x, y, w, th, tb[i].l, tb[i].k, tb[i].on, FALSE, -1); }
        else Button(x, y, w, th, tb[i].l, tb[i].k, tb[i].on, FALSE, tb[i].ic);
        x += w + 8 * S;
    }
    Button(SW - m - wa, y, wa, th, ap, 'a', v->NPending > 0, TRUE, IC_APPLY);
    Button(SW - m - wa - 8 * S - wu, y, wu, th, L"Undo", 'u', v->CanUndo, FALSE, IC_UNDO);
    y += th + 14 * S;
    /* table */
    INTN tx = m, tw = SW - 2 * m, rh = lh + 14 * S;
    INTN cx[8] = { 0, 44, 220, 372, 510, 620, 790, 0 };
    for (int i = 0; i < 7; i++) cx[i] = tx + 12 * S + cx[i] * S * (tw - 24 * S) / (1240 * S);
    CHAR16 *hd[7] = { L"#", L"Name", L"File system", L"Label", L"Size", L"Used", L"Type / flags" };
    INTN bottom = SH - m - (lh + 8 * S) * 3 - 30 * S;
    Round(tx, y, tw, bottom - y, 10 * S, C_PANEL);
    for (int i = 0; i < 7; i++) Text(cx[i], y + 8 * S, FB, hd[i], C_DIM, 0);
    y += rh;
    Fill(tx, y - 3 * S, tw, S, C_LINE);
    UINT32 fit = (UINT32)((bottom - y - 6 * S) / rh), top = 0;
    if (v->Sel >= fit) top = v->Sel - fit + 1;
    for (UINT32 r = top; r < v->NRows && r < top + fit; r++, y += rh) {
        VROW *w = &v->Row[r];
        if (r == v->Sel) Round(tx + 4 * S, y, tw - 8 * S, rh - 2 * S, 6 * S, C_SELROW);
        UINT32 fg = w->Free ? C_DIM : C_TEXT;
        INTN ty = y + (rh - lh) / 2 - S;
        Text(cx[0], ty, FR, w->Num, C_DIM, cx[1] - cx[0] - 6 * S);
        Text(cx[1], ty, FR, w->Name, fg, cx[2] - cx[1] - 10 * S);
        Icon(cx[2], y + (rh - ICON) / 2, CatIcon[w->Cat < 6 ? w->Cat : 0], w->Free ? C_DIM : FsColor(w->Fs));
        Text(cx[2] + ICON + 8 * S, ty, FR, w->Fs, fg, cx[3] - cx[2] - ICON - 14 * S);
        Text(cx[3], ty, FR, w->Label, fg, cx[4] - cx[3] - 10 * S);
        Text(cx[4], ty, FR, w->Size, fg, cx[5] - cx[4] - 10 * S);
        if (w->UsedPm != 0xFFFFFFFF) {
            INTN uw = cx[6] - cx[5] - 24 * S, ux = cx[5], uy = y + rh - 9 * S;
            Text(ux, ty - 3 * S, FR, w->Used, fg, uw);
            Round(ux, uy, uw, 4 * S, 2 * S, C_PANEL2);
            INTN f = (INTN)(uw * (UINT64)(w->UsedPm > 1000 ? 1000 : w->UsedPm) / 1000);
            if (f > 0) Round(ux, uy, f, 4 * S, 2 * S, w->UsedPm > 900 ? C_ORANGE : C_ACCENT);
        } else Text(cx[5], ty, FR, w->Used, C_DIM, cx[6] - cx[5] - 10 * S);
        UINT32 fc = w->Warn ? C_RED : w->Boot ? C_YELLOW : w->Pending ? C_ACCENT : C_DIM;
        Text(cx[6], ty, FR, w->Flags, fc, tx + tw - cx[6] - 12 * S);
        Hit(tx, y, tw, rh, UI_ROW, 0, r);
    }
    /* footer: pending operations, disk status, last message */
    y = bottom + 10 * S;
    if (v->NPending) {
        CHAR16 t[220]; SPrint(t, sizeof(t), L"%d pending operation%s - nothing is written until you Apply.   Last: %s",
                              v->NPending, v->NPending == 1 ? L"" : L"s", v->Pending[0]);
        Icon(m, y + (lh - ICON) / 2, IC_INFO, C_YELLOW); Text(m + ICON + 8 * S, y, FR, t, C_YELLOW, SW - 2 * m - ICON - 8 * S);
    } else Text(m, y, FR, L"No pending operations.", C_DIM, 0);
    y += lh + 8 * S;
    if (v->Status[0]) { Icon(m, y + (lh - ICON) / 2, IC_WARN, C_RED); Text(m + ICON + 8 * S, y, FR, v->Status, C_RED, SW - 2 * m - ICON - 8 * S); }
    y += lh + 8 * S;
    if (v->Msg[0]) { Icon(m, y + (lh - ICON) / 2, IC_OK, C_GREEN); Text(m + ICON + 8 * S, y, FR, v->Msg[0] == ' ' ? v->Msg + 1 : v->Msg, C_GREEN, SW - 2 * m - ICON - 8 * S); }
    /* while dragging: the new size, under the bar */
    if (Drag && DragRow < v->NRows) {
        VROW *w = &v->Row[DragRow];
        CHAR16 now[32], was[32], t[120];
        GHum((DragEnd - w->S + 1) * v->SectorBytes, now); GHum((w->E - w->S + 1) * v->SectorBytes, was);
        SPrint(t, sizeof(t), L"New size %s   (now %s)", now, was);
        INTN tw = TextW(FB, t) + 28 * S, tx2 = DragX - tw / 2, ty2 = bary + bh + 6 * S, h2 = FB->height + 14 * S;
        if (tx2 < m) tx2 = m; if (tx2 + tw > SW - m) tx2 = SW - m - tw;
        Round(tx2 + 3 * S, ty2 + 4 * S, tw, h2, 8 * S, P.shadow); Round(tx2, ty2, tw, h2, 8 * S, C_ACCENT);
        Text(tx2 + 14 * S, ty2 + 7 * S, FB, t, 0xFFFFFF, 0);
    }
    if (MvOn && MvRow < v->NRows) {
        VROW *w = &v->Row[MvRow]; CHAR16 by[32], t[120];
        UINT64 d = MvStart > w->S ? MvStart - w->S : w->S - MvStart;
        GHum(d * v->SectorBytes, by);
        if (d) SPrint(t, sizeof(t), L"Move %s to the %s", by, MvStart < w->S ? L"left" : L"right"); else StrCpy(t, L"Move: where it is now");
        INTN tw = TextW(FB, t) + 28 * S, cx = BarX0 + (INTN)(MvStart * (UINT64)BarW / v->DiskSectors), tx2 = cx, ty2 = bary + bh + 6 * S, h2 = FB->height + 14 * S;
        if (tx2 < m) tx2 = m; if (tx2 + tw > SW - m) tx2 = SW - m - tw;
        Round(tx2 + 3 * S, ty2 + 4 * S, tw, h2, 8 * S, P.shadow); Round(tx2, ty2, tw, h2, 8 * S, C_ACCENT);
        Text(tx2 + 14 * S, ty2 + 7 * S, FB, t, 0xFFFFFF, 0);
    }
    if (!Drag && !MvOn) { CopyMem(Saved, Fb, SW * SH * 4); DimOk = FALSE; }
    Present();
}

/* ---------------------------------------------------------------- dialogs */
#define MAXL 40
static UINTN Wrap(CHAR16 *text, CHAR16 lines[MAXL][200], INTN maxw) {
    UINTN n = 0; CHAR16 *p = text;
    while (*p && n < MAXL) {
        CHAR16 line[200]; UINTN k = 0;
        while (*p && *p != '\n' && *p != '\r' && k < 199) line[k++] = *p++;
        line[k] = 0;
        while (*p == '\r') p++;
        if (*p == '\n') p++;
        /* wrap at spaces */
        CHAR16 *s = line;
        do {
            UINTN cut = StrLen(s);
            while (TextW(FR, s) > maxw && cut > 1) {
                CHAR16 save = s[cut]; s[cut] = 0; INTN w = TextW(FR, s); s[cut] = save;
                if (w <= maxw) { UINTN c2 = cut; while (c2 > 0 && s[c2] != ' ') c2--; if (c2 > 0) cut = c2; break; }
                cut--;
            }
            if (n < MAXL) { StrnCpy(lines[n], s, cut); lines[n][cut] = 0; n++; }
            s += cut; while (*s == ' ') s++;
        } while (*s && n < MAXL);
    }
    return n;
}
typedef struct { CHAR16 *l; CHAR16 key; UINT16 scan; BOOLEAN primary, danger; } DBTN;
static CHAR16 WrapBuf[MAXL][200];
/* draw a card; returns the y where extra content (field, list) goes */
static VOID Card(CHAR16 *title, CHAR16 *text, BOOLEAN warn, INTN extra, DBTN *b, UINTN nb, INTN *ox, INTN *oy, INTN *ow) {
    if (!DimOk) { for (INTN i = 0; i < SW * SH; i++) Dim[i] = Mix(0, Saved[i], 140); DimOk = TRUE; }
    CopyMem(Fb, Dim, SW * SH * 4);
    NHits = 0;
    INTN w = 640 * S; if (w > SW - 40 * S) w = SW - 40 * S;
    INTN pad = 22 * S, lh = FR->height + 4 * S;
    UINTN n = text ? Wrap(text, WrapBuf, w - 2 * pad) : 0;
    INTN h = pad + FB->height + 14 * S + (INTN)n * lh + extra + 18 * S + (FR->height + 16 * S) + pad;
    if (h > SH - 20 * S) h = SH - 20 * S;
    INTN x = (SW - w) / 2, y = (SH - h) / 2;
    Round(x + 4 * S, y + 6 * S, w, h, 14 * S, P.shadow);
    Round(x, y, w, h, 14 * S, C_PANEL);
    INTN yy = y + pad;
    Icon(x + pad, yy + (FB->height - ICON) / 2, warn ? IC_WARN : IC_INFO, warn ? C_RED : C_ACCENT);
    Text(x + pad + ICON + 10 * S, yy, FB, title, C_TEXT, w - 2 * pad - ICON - 10 * S);
    yy += FB->height + 14 * S;
    for (UINTN i = 0; i < n && yy < y + h - pad; i++, yy += lh) Text(x + pad, yy, FR, WrapBuf[i], C_TEXT, w - 2 * pad);
    *ox = x + pad; *oy = yy; *ow = w - 2 * pad;
    INTN bh = FR->height + 16 * S, bx = x + w - pad, by = y + h - pad - bh;
    for (UINTN i = nb; i-- > 0;) {
        INTN bw = BtnW(b[i].l); bx -= bw;
        Round(bx, by, bw, bh, 7 * S, b[i].danger ? C_RED : b[i].primary ? C_ACCENT : C_PANEL2);
        TextC(bx + bw / 2, by + 8 * S, FR, b[i].l, (b[i].danger || b[i].primary) ? 0xFFFFFF : C_TEXT);
        Hit(bx, by, bw, bh, b[i].scan, b[i].key, 0);
        bx -= 10 * S;
    }
}
static VOID SaveMain(VOID) { }
static VOID Restore(VOID) { NHits = 0; if (Last) GuiDraw(Last); else { CopyMem(Fb, Saved, SW * SH * 4); Present(); } }

VOID GuiNote(CHAR16 *title, CHAR16 *text, BOOLEAN warn) {
    SaveMain();
    DBTN b[1] = { { L"OK", CHAR_CARRIAGE_RETURN, 0, TRUE, FALSE } };
    INTN x, y, w; Card(title, text, warn, 0, b, 1, &x, &y, &w); Present();
    for (;;) { EFI_INPUT_KEY k = GuiKey(); if (k.UnicodeChar || k.ScanCode == 0x17) break; }
    Restore();
}
BOOLEAN GuiAsk(CHAR16 *title, CHAR16 *text, BOOLEAN warn) {
    SaveMain();
    DBTN b[2] = { { L"No", 'n', 0, FALSE, FALSE }, { L"Yes", 'y', 0, !warn, warn } };
    INTN x, y, w; Card(title, text, warn, 0, b, 2, &x, &y, &w); Present();
    BOOLEAN r;
    for (;;) {
        EFI_INPUT_KEY k = GuiKey();
        if (k.UnicodeChar == 'y' || k.UnicodeChar == 'Y') { r = TRUE; break; }
        if (k.UnicodeChar == 'n' || k.UnicodeChar == 'N' || k.ScanCode == 0x17) { r = FALSE; break; }
    }
    Restore();
    return r;
}
BOOLEAN GuiInput(CHAR16 *title, CHAR16 *text, CHAR16 *buf, UINTN max) {
    SaveMain();
    DBTN b[2] = { { L"Cancel", 0, 0x17, FALSE, FALSE }, { L"OK", CHAR_CARRIAGE_RETURN, 0, TRUE, FALSE } };
    INTN fh = FR->height + 14 * S, x, y, w;
    UINTN len = StrLen(buf); BOOLEAN r;
    for (;;) {
        Card(title, text, FALSE, fh + 12 * S, b, 2, &x, &y, &w);
        y += 8 * S;
        Round(x, y, w, fh, 6 * S, P.field); Frame(x, y, w, fh, S, C_ACCENT);
        INTN tw = Text(x + 10 * S, y + 7 * S, FR, buf, C_TEXT, w - 24 * S);
        Fill(x + 10 * S + tw + S, y + 6 * S, 2 * S, FR->height + 2 * S, C_ACCENT);
        Present();
        EFI_INPUT_KEY k = GuiKey();
        if (k.ScanCode == 0x17) { r = FALSE; break; }
        if (k.UnicodeChar == CHAR_CARRIAGE_RETURN) { r = TRUE; break; }
        if (k.UnicodeChar == CHAR_BACKSPACE) { if (len) buf[--len] = 0; continue; }
        if (k.UnicodeChar >= 32 && k.UnicodeChar < 127 && len < max) { buf[len++] = k.UnicodeChar; buf[len] = 0; }
    }
    Restore();
    return r;
}
int GuiChoose(CHAR16 *title, CHAR16 *text, CHAR16 **items, UINTN n, UINTN def) {
    SaveMain();
    DBTN b[2] = { { L"Cancel", 0, 0x17, FALSE, FALSE }, { L"OK", CHAR_CARRIAGE_RETURN, 0, TRUE, FALSE } };
    INTN ih = FR->height + 10 * S, x, y, w, vis = n < 10 ? (INTN)n : 10;
    UINTN sel = def, top = 0; int r;
    for (;;) {
        if (sel < top) top = sel;
        if (sel >= top + (UINTN)vis) top = sel - vis + 1;
        Card(title, text, FALSE, vis * ih + 12 * S, b, 2, &x, &y, &w);
        y += 6 * S;
        Round(x, y, w, vis * ih, 6 * S, P.field);
        for (UINTN i = top; i < n && i < top + (UINTN)vis; i++) {
            INTN iy = y + (INTN)(i - top) * ih;
            if (i == sel) Round(x + 3 * S, iy + S, w - 6 * S, ih - 2 * S, 5 * S, C_SELROW);
            CHAR16 t[100]; SPrint(t, sizeof(t), L"%2d   %s", i + 1, items[i]);
            Text(x + 12 * S, iy + 5 * S, FR, t, C_TEXT, w - 24 * S);
            Hit(x, iy, w, ih, UI_ROW, 0, (UINT32)i);
        }
        Present();
        EFI_INPUT_KEY k = GuiKey();
        if (k.ScanCode == 0x17) { r = -1; break; }
        if (k.UnicodeChar == CHAR_CARRIAGE_RETURN) { r = (int)sel; break; }
        if (k.ScanCode == 1 && sel > 0) sel--;
        if (k.ScanCode == 2 && sel + 1 < n) sel++;
        if (k.ScanCode == UI_ROW) { if (ClickRow == sel) { r = (int)sel; break; } sel = ClickRow; }
        if (k.UnicodeChar >= '1' && k.UnicodeChar <= '9' && (UINTN)(k.UnicodeChar - '1') < n) sel = k.UnicodeChar - '1';
    }
    Restore();
    return r;
}
VOID GuiProgress(CHAR8 *what, UINT32 pm) {
    CHAR16 t[80]; UINTN i; for (i = 0; what[i] && i < 79; i++) t[i] = (UINT8)what[i];
    t[i] = 0;
    INTN x, y, w; Card(L"Applying - do not power off", t, FALSE, 30 * S, NULL, 0, &x, &y, &w);
    y += 10 * S;
    Round(x, y, w, 10 * S, 5 * S, C_PANEL2);
    INTN f = (INTN)(w * (UINT64)(pm > 1000 ? 1000 : pm) / 1000);
    if (f > 0) Round(x, y, f, 10 * S, 5 * S, C_ACCENT);
    Present();
}
