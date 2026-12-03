// Windows at least this wide (vp) get the two-column main page and centered floating sheets.
const WIDE_WINDOW_VP = 600;

export function isWideWindow(width: number): boolean {
  return width >= WIDE_WINDOW_VP;
}

export function sheetType(width: number): SheetType {
  return isWideWindow(width) ? SheetType.CENTER : SheetType.BOTTOM;
}

export const SHEET_BACKGROUND: ResourceColor = $r('sys.color.ohos_id_color_dialog_bg');

export function floatingSheet(width: number, height: SheetSize | number, onDisappear: () => void,
  onWillDismiss: (action: DismissSheetAction) => void): SheetOptions {
  return {
    preferType: sheetType(width),
    height: height,
    width: isWideWindow(width) ? Math.min(720, width * 0.7) : undefined,
    showClose: false,
    dragBar: false,
    backgroundColor: SHEET_BACKGROUND,
    enableOutsideInteractive: false,
    onDisappear: onDisappear,
    onWillDismiss: onWillDismiss
  };
}
