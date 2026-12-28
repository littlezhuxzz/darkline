import { common } from '@kit.AbilityKit';
import { fileIo as fs, fileShare, fileUri } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN: number = 0x5200;
const TAG: string = 'DarklineFileBridge';
const MAX_PERSISTED_URIS: number = 100;

interface PersistedUriEntry {
  uri: string;
  mode: number;
}

function storePath(ctx: common.UIAbilityContext): string {
  return `${ctx.filesDir}/persisted_uris.json`;
}

function readEntries(ctx: common.UIAbilityContext): Array<PersistedUriEntry> {
  const path = storePath(ctx);
  try {
    if (!fs.accessSync(path)) {
      return [];
    }
    const text = fs.readTextSync(path);
    const parsed = JSON.parse(text) as Array<PersistedUriEntry>;
    if (Array.isArray(parsed)) {
      return parsed.filter((e: PersistedUriEntry) => typeof e.uri === 'string' && e.uri.length > 0);
    }
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'read persisted_uris.json failed: %{public}s', JSON.stringify(err));
  }
  return [];
}

function writeEntries(ctx: common.UIAbilityContext, entries: Array<PersistedUriEntry>): void {
  const trimmed = entries.slice(-MAX_PERSISTED_URIS);
  const path = storePath(ctx);
  try {
    const file = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.TRUNC | fs.OpenMode.WRITE_ONLY);
    try {
      fs.writeSync(file.fd, JSON.stringify(trimmed));
    } finally {
      fs.closeSync(file);
    }
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'write persisted_uris.json failed: %{public}s', JSON.stringify(err));
  }
}

function recordEntry(ctx: common.UIAbilityContext, uri: string, mode: number): void {
  const entries = readEntries(ctx).filter((e: PersistedUriEntry) => e.uri !== uri);
  entries.push({ uri, mode });
  writeEntries(ctx, entries);
}

function stageUriFallback(ctx: common.UIAbilityContext, uri: string): string | undefined {
  try {
    const inboxDir = `${ctx.filesDir}/inbox`;
    try {
      fs.mkdirSync(inboxDir, true);
    } catch (_err) {
      // Already exists.
    }
    const parsed = new fileUri.FileUri(uri);
    const baseName = parsed.name.length > 0 ? parsed.name : `doc_${Date.now()}.pdf`;
    const destPath = `${inboxDir}/${baseName}`;
    const src = fs.openSync(uri, fs.OpenMode.READ_ONLY);
    try {
      const dst = fs.openSync(destPath, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        fs.copyFileSync(src.fd, dst.fd);
      } finally {
        fs.closeSync(dst);
      }
    } finally {
      fs.closeSync(src);
    }
    return destPath;
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'stage fallback failed for %{public}s: %{public}s', uri, JSON.stringify(err));
    return undefined;
  }
}

/**
 * Persists URI access permissions (preferring READ | WRITE, falling back to READ) and returns
 * the real POSIX path directly without copying into `inbox/`. Falls back to staging only when
 * direct path access cannot be opened.
 */
export async function persistAndResolveUri(
  ctx: common.UIAbilityContext,
  uri: string,
  wantWrite: boolean,
): Promise<string | undefined> {
  if (uri.length === 0) {
    return undefined;
  }
  const rwMode = fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE;
  const rMode = fileShare.OperationMode.READ_MODE;
  let grantedMode = 0;

  if (wantWrite) {
    try {
      await fileShare.persistPermission([{ uri, operationMode: rwMode }]);
      grantedMode = rwMode;
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'persistPermission RW failed for %{public}s: %{public}s', uri, JSON.stringify(err));
    }
  }
  if (grantedMode === 0) {
    try {
      await fileShare.persistPermission([{ uri, operationMode: rMode }]);
      grantedMode = rMode;
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'persistPermission R failed for %{public}s: %{public}s', uri, JSON.stringify(err));
    }
  }
  if (grantedMode !== 0) {
    recordEntry(ctx, uri, grantedMode);
    try {
      await fileShare.activatePermission([{ uri, operationMode: grantedMode }]);
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'activatePermission failed for %{public}s: %{public}s', uri, JSON.stringify(err));
    }
  }

  let directPath = '';
  try {
    directPath = new fileUri.FileUri(uri).path;
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'FileUri parse failed for %{public}s: %{public}s', uri, JSON.stringify(err));
  }

  if (directPath.length > 0) {
    try {
      const fd = fs.openSync(directPath, fs.OpenMode.READ_ONLY);
      fs.closeSync(fd);
      hilog.info(DOMAIN, TAG, 'Direct file path active (mode=%{public}d): %{public}s', grantedMode, directPath);
      return directPath;
    } catch (err) {
      hilog.warn(DOMAIN, TAG, 'Direct openSync failed for %{public}s, falling back to staging: %{public}s',
        directPath, JSON.stringify(err));
    }
  }

  return stageUriFallback(ctx, uri);
}

/**
 * Re-activates previously persisted file URI permissions during app startup.
 */
export async function activatePersistedPermissions(ctx: common.UIAbilityContext): Promise<void> {
  const entries = readEntries(ctx);
  if (entries.length === 0) {
    return;
  }
  const policies: Array<fileShare.PolicyInfo> = entries.map((e: PersistedUriEntry) => {
    const p: fileShare.PolicyInfo = {
      uri: e.uri,
      operationMode: e.mode,
    };
    return p;
  });
  try {
    await fileShare.activatePermission(policies);
    hilog.info(DOMAIN, TAG, 'Activated %{public}d persisted URI permission(s)', policies.length);
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'Batch activatePermission failed: %{public}s', JSON.stringify(err));
  }
}
