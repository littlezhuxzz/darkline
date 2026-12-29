/**
 * Type declarations for `libentry.so` (NAPI module `nm_modname = "entry"`).
 * DevEco resolves `import runeNapi from 'libentry.so'` to this file via the
 * sibling `oh-package.json5`.
 */
export interface FileDialogRequestInfo {
  id: number;
  kind: number;
  multiple: boolean;
  fileName: string;
  filters: string;
}

export interface PrintJobInfo {
  id: number;
  path: string;
  title: string;
}

export interface OpenPathRequestInfo {
  action: number;
  path: string;
}

export interface WindowCmdInfo {
  cmd: number;
  arg: number;
}

export type OcrHandlerFn = (
  jobId: number,
  rgba: ArrayBuffer,
  width: number,
  height: number,
  detectDirection: boolean,
) => void;

export interface RuneNapiModule {
  /** Initialize Rust runtime once; returns 0 on success. */
  start(): number;
  /** Set display density (physical px per logical point). */
  setDensity(density: number): void;
  /** Report the device product model (used to pick the CPU renderer on emulators). */
  setDeviceModel(model: string): void;
  /** Pause native vsync frame callbacks and invoke on_rest. */
  onBackground(): void;
  /** Resume native vsync frame callbacks. */
  onForeground(): void;
  /** Flush app session and shut down cleanly. */
  shutdown(): void;
  /** Commit UTF-8 IME text to Rust. */
  sendImeText(text: string): void;
  /** Set/clear UTF-8 IME composing string in Rust. */
  setImeComposing(text: string): void;
  /** Delete `before` / `after` characters around the cursor. */
  deleteSurrounding(before: number, after: number): void;
  /** Register sandbox dirs (preferencesDir, filesDir, cacheDir) before start. */
  setAppDirs(configDir: string, dataDir: string, cacheDir: string): void;
  /** Finish the active IME composition preview. */
  finishIme(): void;
  /** Cancel/discard the active IME composition preview. */
  cancelIme(): void;
  /** Report XComponent surface screen origin in logical points (vp). */
  setSurfaceOrigin(xVp: number, yVp: number): void;
  /** Set bottom software-keyboard overlap in logical points for caret auto-reveal. */
  setKeyboardInset(pointsVp: number): void;
  /** Report OS dark mode so Rune themes follow system appearance. */
  setDarkMode(dark: boolean): void;
  /** Fallback ArkTS touch forwarding (logical coordinates). */
  dispatchTouch(action: number, pointerId: number, x: number, y: number): void;
  /** Mouse/hover event (action: 0=press,1=release,2=move,3=leave; button: 1/2/4/8/16). */
  dispatchMouse(action: number, button: number, x: number, y: number): void;
  /** Scroll wheel / pinch event (phase: 0=begin,1=update,2=end). */
  dispatchAxis(x: number, y: number, dx: number, dy: number, pinchScale: number, phase: number): void;
  /** Physical key event (action: 0=down,1=up; mods: 1=shift,2=ctrl,4=alt,8=meta). */
  dispatchKey(action: number, keyCode: number, modsMask: number, text: string): void;
  /** Report window active/inactive focus change. */
  setFocus(focused: boolean): void;
  /** Open a local sandbox file path (e.g. from want.uri). */
  openFile(path: string): void;
  /** Resolve a pending file dialog returned by pollFileDialog(). */
  answerFileDialog(id: number, cancelled: boolean, pathsJoined: string): void;
  /** Return active cursor style code (0..14). */
  getCursor(): number;
  /** Poll for a pending file dialog request, or undefined if none. */
  pollFileDialog(): FileDialogRequestInfo | undefined;
  /** Bind FrameNode surface lifecycle via OH_ArkUI_SurfaceHolder. */
  bindSurface(nodeContent: object): void;
  /** Unbind FrameNode surface lifecycle. */
  unbindSurface(): void;
  /** Register ArkTS CoreVisionKit OCR callback handler. */
  registerOcrHandler(handler: OcrHandlerFn): void;
  /** Complete an in-flight OCR job with JSON payload or error message. */
  completeOcr(jobId: number, ok: boolean, jsonOrError: string): void;
  /** Poll queued external URL open request, or undefined if none. */
  pollOpenUrl(): string | undefined;
  /** Poll queued local path open/reveal request, or undefined if none. */
  pollOpenPath(): OpenPathRequestInfo | undefined;
  /** Poll queued spooled print job request, or undefined if none. */
  pollPrint(): PrintJobInfo | undefined;
  /** Finish an active print job (status 0 = done/cancelled, non-zero = error). */
  finishPrint(id: number, status: number, errMsg: string): void;
  /** Poll pending window title update, or undefined if unchanged. */
  pollWindowTitle(): string | undefined;
  /** Poll pending window command (1=fullscreen, 2=minimize, 3=close, 4=userClose). */
  pollWindowCmd(): WindowCmdInfo | undefined;
  /** Sync confirmed window fullscreen/maximized state back to Rust. */
  setWindowState(fullScreen: boolean, maximized: boolean): void;
  /** Ask Rune's on_close_request handler whether the window may close immediately. */
  requestClose(): boolean;
  /** Forward file drag enter/move (over=true) or leave (over=false). */
  dispatchDropHover(over: boolean, x: number, y: number): void;
  /** Forward dropped newline-separated local file paths. */
  dispatchDropFiles(pathsJoined: string, x: number, y: number): void;
  /** Forward stylus hover move with optional tilt angles in degrees. */
  dispatchPenHover(pointerId: number, x: number, y: number, tiltX: number, tiltY: number): void;
}

declare const runeNapi: RuneNapiModule;
export default runeNapi;
