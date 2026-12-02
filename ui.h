/* ui.h - what the main screen shows, built once by PartMgr.c and drawn by the text UI or the graphical one (gui.c). */
#ifndef PARTMGR_UI_H
#define PARTMGR_UI_H
#include <efi.h>
#include <efilib.h>

#define VMAXROWS 300
#define VMAXDISK 16
typedef struct {
    CHAR16 Num[8], Name[40], Fs[16], Label[48], Size[24], Used[24], Flags[96], TypeTag[24];
    UINT32 UsedPm;            /* used / size in 1/1000, or 0xFFFFFFFF if unknown */
    UINT64 S, E;              /* sectors, for the layout bar */
    BOOLEAN Free, Boot, Warn, Pending;
} VROW;

typedef struct {
    CHAR16 DiskTab[VMAXDISK][48];
    UINT32 NDisk, Cur;
    CHAR16 DiskLine[200];
    BOOLEAN BootDisk;
    UINT64 DiskSectors;
    VROW Row[VMAXROWS];
    UINT32 NRows, Sel;
    UINT32 NPending;
    CHAR16 Pending[4][160];   /* the last few pending operations */
    CHAR16 Status[160];       /* disk status (red) */
    CHAR16 Msg[160];          /* last action (green) */
    BOOLEAN CanEdit, OnPart, OnFree, CanUndo;
} VIEW;

/* gui.c */
BOOLEAN GuiInit(BOOLEAN wantPointer);
VOID GuiDone(VOID);
VOID GuiDraw(VIEW *v);
EFI_INPUT_KEY GuiKey(VOID);                          /* keys, and clicks turned into the same keys */
VOID GuiNote(CHAR16 *title, CHAR16 *text, BOOLEAN warn);
BOOLEAN GuiAsk(CHAR16 *title, CHAR16 *text, BOOLEAN warn);
BOOLEAN GuiInput(CHAR16 *title, CHAR16 *text, CHAR16 *buf, UINTN max);
int GuiChoose(CHAR16 *title, CHAR16 *text, CHAR16 **items, UINTN n, UINTN def);
VOID GuiProgress(CHAR8 *what, UINT32 pm);
UINT32 GuiClickRow(VOID);                            /* after GuiKey returned UI_ROW: the row that was clicked */
UINT32 GuiClickDisk(VOID);
VOID GuiPointerInfo(CHAR16 *out, UINTN size);

/* synthetic scan codes GuiKey returns for clicks that aren't a key */
#define UI_ROW  0x7F01
#define UI_DISK 0x7F02
#endif
