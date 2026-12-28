import { textRecognition } from '@kit.CoreVisionKit';
import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { NativeBridge } from './NativeBridge';

const DOMAIN: number = 0x5200;
const TAG: string = 'DarklineOcrBridge';

let ocrInitialized: boolean = false;
let ocrInitPromise: Promise<boolean> | undefined = undefined;

async function ensureOcrInitialized(): Promise<boolean> {
  if (ocrInitialized) {
    return true;
  }
  if (ocrInitPromise !== undefined) {
    return ocrInitPromise;
  }
  ocrInitPromise = textRecognition.init().then((ok: boolean) => {
    ocrInitialized = ok;
    hilog.info(DOMAIN, TAG, 'CoreVisionKit textRecognition.init() => %{public}s', ok ? 'true' : 'false');
    return ok;
  }).catch((err: Object) => {
    hilog.warn(DOMAIN, TAG, 'CoreVisionKit textRecognition.init() failed: %{public}s', JSON.stringify(err));
    ocrInitPromise = undefined;
    return false;
  });
  return ocrInitPromise;
}

export function registerOcrHandler(): void {
  NativeBridge.registerOcrHandler((
    jobId: number,
    rgba: ArrayBuffer,
    width: number,
    height: number,
    detectDirection: boolean,
  ) => {
    runOcrJob(jobId, rgba, width, height, detectDirection);
  });
}

async function runOcrJob(
  jobId: number,
  rgba: ArrayBuffer,
  width: number,
  height: number,
  detectDirection: boolean,
): Promise<void> {
  let pixelMap: image.PixelMap | undefined = undefined;
  try {
    const ready = await ensureOcrInitialized();
    if (!ready) {
      NativeBridge.completeOcr(jobId, false, 'CoreVisionKit initialization failed');
      return;
    }
    const opts: image.InitializationOptions = {
      size: { width, height },
      pixelFormat: image.PixelMapFormat.RGBA_8888,
      editable: false,
    };
    pixelMap = await image.createPixelMap(rgba, opts);
    const result = await textRecognition.recognizeText(
      { pixelMap },
      { isDirectionDetectionSupported: detectDirection },
    );
    const payload = JSON.stringify({ blocks: result.blocks ?? [] });
    NativeBridge.completeOcr(jobId, true, payload);
  } catch (err) {
    const msg = JSON.stringify(err);
    hilog.warn(DOMAIN, TAG, 'OCR job %{public}d failed: %{public}s', jobId, msg);
    NativeBridge.completeOcr(jobId, false, msg);
  } finally {
    if (pixelMap !== undefined) {
      try {
        await pixelMap.release();
      } catch (_err) {
        // Ignore release error.
      }
    }
  }
}
