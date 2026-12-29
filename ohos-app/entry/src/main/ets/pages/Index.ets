import { common } from '@kit.AbilityKit';
import { unifiedDataChannel } from '@kit.ArkData';
import { display, NodeContent, window } from '@kit.ArkUI';
import { BusinessError, print } from '@kit.BasicServicesKit';
import { fileIo as fs, fileUri, picker } from '@kit.CoreFileKit';
import { pointer } from '@kit.InputKit';
import { persistAndResolveUri } from '../common/FileBridge';
import { FileDialogRequestInfo, NativeBridge } from '../common/NativeBridge';
import { registerOcrHandler } from '../common/OcrBridge';

function mapTouchAction(type: TouchType): number {
  switch (type) {
    case TouchType.Down:
      return 0;
    case TouchType.Up:
      return 1;
    case TouchType.Move:
      return 2;
    case TouchType.Cancel:
      return 3;
    default:
      return -1;
  }
}

function mapMouseButton(btn: MouseButton): number {
  switch (btn) {
    case MouseButton.Left:
      return 1;
    case MouseButton.Right:
      return 2;
    case MouseButton.Middle:
      return 4;
    case MouseButton.Back:
      return 8;
    case MouseButton.Forward:
      return 16;
    default:
      return 0;
  }
}

function mapCursorStyle(code: number): pointer.PointerStyle {
  switch (code) {
    case 1:
      return pointer.PointerStyle.HAND_POINTING;
    case 2:
      return pointer.PointerStyle.TEXT_CURSOR;
    case 3:
      return pointer.PointerStyle.CROSS;
    case 4:
      return pointer.PointerStyle.HAND_OPEN;
    case 5:
      return pointer.PointerStyle.HAND_GRABBING;
    case 6:
      return pointer.PointerStyle.MOVE;
    case 7:
      return pointer.PointerStyle.CURSOR_FORBID;
    case 8:
      return pointer.PointerStyle.WEST_EAST;
    case 9:
      return pointer.PointerStyle.NORTH_SOUTH;
    case 10:
      return pointer.PointerStyle.NORTH_EAST_SOUTH_WEST;
    case 11:
      return pointer.PointerStyle.NORTH_WEST_SOUTH_EAST;
    case 13:
      return pointer.PointerStyle.ZOOM_IN;
    case 14:
      return pointer.PointerStyle.ZOOM_OUT;
    default:
      return pointer.PointerStyle.DEFAULT;
  }
}

@Entry
@Component
struct Index {
  @StorageLink('appForeground') @Watch('onAppForegroundChange') appForeground: boolean = true;
  @StorageLink('statusBarTopVp') @Watch('onTopInsetChange') statusBarTopVp: number = 0;
  @StorageLink('navBarBottomVp') navBarBottomVp: number = 0;
  private rootSlot: NodeContent = new NodeContent();
  private stackGlobalX: number = 0;
  private stackGlobalY: number = 0;
  private lastCursor: number = -1;
  private windowId: number = -1;
  private windowRef: window.Window | undefined = undefined;
  private dialogInFlight: boolean = false;
  private pollTimer: number = -1;
  private lastPinchRatio: number = 0;
  private ctrlDown: boolean = false;
  private shiftDown: boolean = false;
  private altDown: boolean = false;
  private metaDown: boolean = false;

  aboutToAppear(): void {
    try {
      const disp = display.getDefaultDisplaySync();
      if (disp !== undefined && disp !== null && disp.densityPixels > 0) {
        NativeBridge.setDensity(disp.densityPixels);
      }
    } catch (err) {
      console.warn(`[Index] density query failed: ${JSON.stringify(err)}`);
    }
    try {
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      window.getLastWindow(ctx).then((win: window.Window) => {
        this.windowRef = win;
        this.windowId = win.getWindowProperties().id;
      }).catch((_err: Object) => {
        // Ignore if window ID cannot be queried yet.
      });
    } catch (_err) {
      // Ignore.
    }
    registerOcrHandler();
    NativeBridge.start();
    if (this.appForeground) {
      NativeBridge.onForeground();
    }
    this.pollTimer = setInterval(() => {
      this.syncDesktopState();
    }, 150);
  }

  aboutToDisappear(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  onAppForegroundChange(): void {
    if (this.appForeground) {
      NativeBridge.onForeground();
    } else {
      NativeBridge.onBackground();
    }
  }

  onTopInsetChange(): void {
    NativeBridge.setSurfaceOrigin(this.stackGlobalX, this.stackGlobalY + this.statusBarTopVp);
  }

  private reportAreaOrigin(area: Area): void {
    const gx = typeof area.globalPosition.x === 'number' ? area.globalPosition.x : 0;
    const gy = typeof area.globalPosition.y === 'number' ? area.globalPosition.y : 0;
    this.stackGlobalX = gx;
    this.stackGlobalY = gy;
    NativeBridge.setSurfaceOrigin(gx, gy + this.statusBarTopVp);
  }

  private syncDesktopState(): void {
    if (!this.appForeground) {
      return;
    }
    const cursor = NativeBridge.getCursor();
    if (cursor !== this.lastCursor && this.windowId >= 0) {
      this.lastCursor = cursor;
      try {
        pointer.setPointerStyleSync(this.windowId, mapCursorStyle(cursor));
      } catch (_err) {
        // Some form factors ignore pointer style changes.
      }
    }
    if (!this.dialogInFlight) {
      const req = NativeBridge.pollFileDialog();
      if (req !== undefined) {
        this.handleFileDialog(req);
      }
    }
    this.drainOpenUrls();
    this.drainOpenPaths();
    this.drainPrintJobs();
    this.drainWindowUpdates();
  }

  private drainOpenUrls(): void {
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    while (true) {
      const uri = NativeBridge.pollOpenUrl();
      if (uri === undefined) {
        break;
      }
      ctx.openLink(uri, { appLinkingOnly: false }).catch((err: BusinessError) => {
        console.warn(`[Index] openLink failed for ${uri}: ${JSON.stringify(err)}`);
        ctx.startAbility({ action: 'ohos.want.action.viewData', uri }).catch((err2: BusinessError) => {
          console.warn(`[Index] startAbility fallback failed for ${uri}: ${JSON.stringify(err2)}`);
        });
      });
    }
  }

  private drainOpenPaths(): void {
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    while (true) {
      const req = NativeBridge.pollOpenPath();
      if (req === undefined) {
        break;
      }
      let uri = '';
      try {
        uri = fileUri.getUriFromPath(req.path);
      } catch (err) {
        console.warn(`[Index] getUriFromPath failed for ${req.path}: ${JSON.stringify(err)}`);
        continue;
      }
      ctx.startAbility({
        action: 'ohos.want.action.viewData',
        uri,
        flags: 0x00000001, // FLAG_AUTH_READ_URI_PERMISSION
      }).catch((err: BusinessError) => {
        console.warn(`[Index] reveal/open path failed for ${req.path}: ${JSON.stringify(err)}`);
      });
    }
  }

  private drainPrintJobs(): void {
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    while (true) {
      const job = NativeBridge.pollPrint();
      if (job === undefined) {
        break;
      }
      const spoolDir = `${ctx.cacheDir}/print_spool`;
      const spoolPath = `${spoolDir}/job_${job.id}_${Date.now()}_${this.windowId}.pdf`;
      let copied = false;
      let uri = '';
      try {
        try {
          if (!fs.accessSync(spoolDir)) {
            fs.mkdirSync(spoolDir, true);
          }
        } catch (_mkErr) {
          fs.mkdirSync(spoolDir, true);
        }
        const nowSec = Math.floor(Date.now() / 1000);
        try {
          const entries = fs.listFileSync(spoolDir);
          for (const entry of entries) {
            const fullPath = `${spoolDir}/${entry}`;
            try {
              const st = fs.statSync(fullPath);
              if (nowSec - st.mtime > 15 * 60) {
                fs.unlinkSync(fullPath);
              }
            } catch (_stErr) {
              // Ignore per-file stat/unlink failures.
            }
          }
        } catch (_lsErr) {
          // Ignore spool cleanup errors.
        }
        fs.copyFileSync(job.path, spoolPath);
        copied = true;
        uri = fileUri.getUriFromPath(spoolPath);
      } catch (err) {
        if (copied) {
          try {
            fs.unlinkSync(spoolPath);
          } catch (_uErr) {
            // Ignore cleanup failure.
          }
        }
        NativeBridge.finishPrint(job.id, -1, `invalid print spool path: ${JSON.stringify(err)}`);
        continue;
      }
      print.print([uri], ctx).then((task: print.PrintTask) => {
        // Release Darkline's busy flag as soon as the system Print UI opens,
        // because dismissing Print Preview via X never emits succeed/cancel/fail.
        NativeBridge.finishPrint(job.id, 0, '');
        let cleaned = false;
        const cleanup = (): void => {
          if (cleaned) {
            return;
          }
          cleaned = true;
          try {
            task.off('succeed');
            task.off('cancel');
            task.off('fail');
          } catch (_err) {
            // Ignore unsubscribe failures.
          }
          try {
            fs.unlinkSync(spoolPath);
          } catch (_err) {
            // Ignore cleanup failure.
          }
        };
        task.on('succeed', cleanup);
        task.on('cancel', cleanup);
        task.on('fail', cleanup);
      }).catch((err: BusinessError) => {
        try {
          fs.unlinkSync(spoolPath);
        } catch (_uErr) {
          // Ignore cleanup failure.
        }
        NativeBridge.finishPrint(job.id, err.code ?? -1, err.message ?? JSON.stringify(err));
      });
    }
  }

  private drainWindowUpdates(): void {
    const title = NativeBridge.pollWindowTitle();
    if (title !== undefined && this.windowRef !== undefined) {
      this.windowRef.setWindowTitle(title).catch((_err: BusinessError) => {
        // Ignore on form factors without title bars.
      });
    }
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    while (true) {
      const cmd = NativeBridge.pollWindowCmd();
      if (cmd === undefined) {
        break;
      }
      if (cmd.cmd === 1 && this.windowRef !== undefined) {
        this.windowRef.setWindowLayoutFullScreen(cmd.arg !== 0).catch((_err: BusinessError) => {});
      } else if (cmd.cmd === 2 && this.windowRef !== undefined) {
        this.windowRef.minimize().catch((_err: BusinessError) => {});
      } else if (cmd.cmd === 3) {
        ctx.terminateSelf().catch((_err: BusinessError) => {});
      } else if (cmd.cmd === 4) {
        if (NativeBridge.requestClose()) {
          ctx.terminateSelf().catch((_err: BusinessError) => {});
        }
      }
    }
  }

  private handleFileDialog(req: FileDialogRequestInfo): void {
    this.dialogInFlight = true;
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
    const docPicker = new picker.DocumentViewPicker(ctx);
    if (req.kind === 1) {
      const opts = new picker.DocumentSaveOptions();
      if (req.fileName.length > 0) {
        opts.newFileNames = [req.fileName];
      }
      docPicker.save(opts).then(async (uris: Array<string>) => {
        if (uris.length > 0) {
          const resolved = await persistAndResolveUri(ctx, uris[0], true);
          const path = resolved ?? '';
          NativeBridge.answerFileDialog(req.id, path.length === 0, path);
        } else {
          NativeBridge.answerFileDialog(req.id, true, '');
        }
      }).catch((err: Object) => {
        console.warn(`[Index] save dialog failed: ${JSON.stringify(err)}`);
        NativeBridge.answerFileDialog(req.id, true, '');
      }).finally(() => {
        this.dialogInFlight = false;
      });
      return;
    }
    const opts = new picker.DocumentSelectOptions();
    opts.maxSelectNumber = req.multiple ? 20 : 1;
    if (req.kind === 2) {
      opts.selectMode = picker.DocumentSelectMode.FOLDER;
    } else if (req.filters.length > 0) {
      const filters: Array<string> = [];
      let totalLen = 0;
      for (const entry of req.filters.split('\n')) {
        if (entry.length === 0) {
          continue;
        }
        if (totalLen + entry.length > 100) {
          break;
        }
        filters.push(entry);
        totalLen += entry.length;
      }
      if (filters.length > 0) {
        opts.fileSuffixFilters = filters;
      }
    }
    docPicker.select(opts).then(async (uris: Array<string>) => {
      const paths: Array<string> = [];
      for (const uri of uris) {
        if (req.kind === 2) {
          const parsed = new fileUri.FileUri(uri);
          if (parsed.path.length > 0) {
            paths.push(parsed.path);
          }
        } else {
          const resolved = await persistAndResolveUri(ctx, uri, true);
          if (resolved !== undefined) {
            paths.push(resolved);
          }
        }
      }
      NativeBridge.answerFileDialog(req.id, paths.length === 0, paths.join('\n'));
    }).catch((err: Object) => {
      console.warn(`[Index] open dialog failed: ${JSON.stringify(err)}`);
      NativeBridge.answerFileDialog(req.id, true, '');
    }).finally(() => {
      this.dialogInFlight = false;
    });
  }

  private handleTouch(event: TouchEvent): void {
    if (event.source === SourceType.Mouse) {
      return;
    }
    const action = mapTouchAction(event.type);
    if (action < 0 || event.changedTouches === undefined || event.changedTouches.length === 0) {
      return;
    }
    for (const point of event.changedTouches) {
      NativeBridge.dispatchTouch(action, point.id, point.x, point.y - this.statusBarTopVp);
    }
    if (action === 1) {
      this.syncDesktopState();
    }
  }

  private handleMouse(event: MouseEvent): void {
    let action = -1;
    switch (event.action) {
      case MouseAction.Press:
        action = 0;
        break;
      case MouseAction.Release:
        action = 1;
        break;
      case MouseAction.Move:
        action = 2;
        break;
      default:
        return;
    }
    const btn = mapMouseButton(event.button);
    NativeBridge.dispatchMouse(action, btn, event.x, event.y - this.statusBarTopVp);
    this.syncDesktopState();
  }

  private handleAxis(event: AxisEvent): void {
    let phase = 1;
    if (event.action === AxisAction.BEGIN) {
      phase = 0;
      this.lastPinchRatio = 0;
    } else if (event.action === AxisAction.END || event.action === AxisAction.CANCEL) {
      phase = 2;
    }
    const rawDx = event.getHorizontalAxisValue();
    const rawDy = event.getVerticalAxisValue();
    const step = event.scrollStep ?? 0;
    const dx = step > 0 ? -(rawDx / 15.0) * 20.0 : -rawDx;
    const dy = step > 0 ? -(rawDy / 15.0) * 20.0 : -rawDy;
    const ratio = event.getPinchAxisScaleValue();
    let pinchDelta = 0;
    if (ratio > 0) {
      if (this.lastPinchRatio > 0) {
        pinchDelta = ratio / this.lastPinchRatio - 1.0;
      }
      this.lastPinchRatio = ratio;
    }
    if (phase === 2) {
      this.lastPinchRatio = 0;
    }
    NativeBridge.dispatchAxis(event.x, event.y - this.statusBarTopVp, dx, dy, pinchDelta, phase);
  }

  private updateTrackedModifiers(keyCode: number, down: boolean): void {
    if (keyCode === 2047 || keyCode === 2048) {
      this.shiftDown = down;
    } else if (keyCode === 2072 || keyCode === 2073) {
      this.ctrlDown = down;
    } else if (keyCode === 2045 || keyCode === 2046) {
      this.altDown = down;
    } else if (keyCode === 2076 || keyCode === 2077) {
      this.metaDown = down;
    }
  }

  private handleKey(event: KeyEvent): boolean {
    const down = event.type === KeyType.Down;
    const up = event.type === KeyType.Up;
    if (!down && !up) {
      return false;
    }
    this.updateTrackedModifiers(event.keyCode, down);
    let shift = this.shiftDown;
    let ctrl = this.ctrlDown;
    let alt = this.altDown;
    let meta = this.metaDown;
    if (event.getModifierKeyState !== undefined) {
      try {
        shift = shift || event.getModifierKeyState(['Shift']);
        ctrl = ctrl || event.getModifierKeyState(['Ctrl']);
        alt = alt || event.getModifierKeyState(['Alt']);
        meta = meta || event.getModifierKeyState(['Fn']);
      } catch (_err) {
        // Fall back to manually tracked modifier keys.
      }
    }
    const mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0) | (meta ? 8 : 0);
    // Keep system/volume/back keys unhandled so OS navigation still works.
    if (event.keyCode === 16 || event.keyCode === 17 || event.keyCode === 18 || event.keyCode === 22) {
      return false;
    }
    // Ctrl+N (KeyCode.KEYCODE_N = 2030): open a new independent Darkline window process.
    if (down && ctrl && !alt && !shift && event.keyCode === 2030) {
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      ctx.startAbility({
        bundleName: 'com.darkline.hmos',
        abilityName: 'EntryAbility',
        parameters: { windowInstanceKey: `win_${Date.now()}` },
      }).catch((err: BusinessError) => {
        console.warn(`[Index] open new window failed: ${JSON.stringify(err)}`);
      });
      return true;
    }
    const text = event.unicode !== undefined && event.unicode > 0 ? String.fromCodePoint(event.unicode) : '';
    NativeBridge.dispatchKey(down ? 0 : 1, event.keyCode, mods, text);
    this.syncDesktopState();
    return true;
  }

  build() {
    Stack() {
      ContentSlot(this.rootSlot)
    }
    .width('100%')
    .height('100%')
    .padding({ top: this.statusBarTopVp, bottom: this.navBarBottomVp })
    .backgroundColor($r('app.color.start_window_background'))
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
    .focusable(true)
    .defaultFocus(true)
    .onAreaChange((_oldArea: Area, newArea: Area) => {
      this.reportAreaOrigin(newArea);
    })
    .onAttach(() => {
      NativeBridge.setSurfaceOrigin(this.stackGlobalX, this.stackGlobalY + this.statusBarTopVp);
      NativeBridge.bindSurface(this.rootSlot);
    })
    .onDetach(() => {
      NativeBridge.unbindSurface();
    })
    .onTouch((event: TouchEvent) => {
      this.handleTouch(event);
    })
    .onMouse((event: MouseEvent) => {
      this.handleMouse(event);
    })
    .onHover((isHover: boolean) => {
      if (!isHover) {
        NativeBridge.dispatchMouse(3, 0, 0, 0);
      }
    })
    .onAxisEvent((event: AxisEvent) => {
      this.handleAxis(event);
    })
    .onKeyEvent((event: KeyEvent) => {
      return this.handleKey(event);
    })
    .allowDrop(['com.adobe.pdf', 'general.image', 'general.file'])
    .onDragEnter((event: DragEvent) => {
      NativeBridge.dispatchDropHover(true, event.getWindowX(), event.getWindowY() - this.statusBarTopVp);
    })
    .onDragMove((event: DragEvent) => {
      NativeBridge.dispatchDropHover(true, event.getWindowX(), event.getWindowY() - this.statusBarTopVp);
    })
    .onDragLeave(() => {
      NativeBridge.dispatchDropHover(false, 0, 0);
    })
    .onDrop((event: DragEvent) => {
      const x = event.getWindowX();
      const y = event.getWindowY() - this.statusBarTopVp;
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const uris: Array<string> = [];
      try {
        const data = event.getData();
        if (data !== undefined) {
          const records = data.getRecords();
          for (const rec of records) {
            const fileRec = rec as unifiedDataChannel.File;
            if (typeof fileRec.uri === 'string' && fileRec.uri.length > 0) {
              uris.push(fileRec.uri);
            }
          }
        }
      } catch (err) {
        console.warn(`[Index] onDrop getData failed: ${JSON.stringify(err)}`);
      }
      if (uris.length === 0) {
        NativeBridge.dispatchDropHover(false, 0, 0);
        return;
      }
      event.setResult(DragResult.DRAG_SUCCESSFUL);
      Promise.all(uris.map((u: string) => persistAndResolveUri(ctx, u, true))).then((resolved: Array<string | undefined>) => {
        const paths: Array<string> = [];
        for (const p of resolved) {
          if (p !== undefined && p.length > 0) {
            paths.push(p);
          }
        }
        if (paths.length > 0) {
          NativeBridge.dispatchDropFiles(paths.join('\n'), x, y);
        } else {
          NativeBridge.dispatchDropHover(false, 0, 0);
        }
      }).catch((err: Object) => {
        console.warn(`[Index] onDrop resolve failed: ${JSON.stringify(err)}`);
        NativeBridge.dispatchDropHover(false, 0, 0);
      });
    })
  }
}
