import { useCallback, useEffect, useState } from "react";

import { useRuntimePlatform } from "@/platform/RuntimePlatformProvider";

/**
 * Whether Press to talk is waiting for macOS Input Monitoring, with the two
 * ways to grant it. Other shortcuts never need the permission.
 *
 * The status is read again whenever the window regains focus, because the
 * owner grants the permission in System Settings, outside the app.
 */
export function useDesktopShortcutPermission() {
  const platform = useRuntimePlatform();
  const bridge = platform.isDesktop
    ? platform.desktopBridge.shortcuts
    : undefined;
  const [requiresPermission, setRequiresPermission] = useState(false);

  useEffect(() => {
    if (!bridge) return;
    let active = true;
    const apply = (status: DesktopShortcutsStatus) => {
      if (active) setRequiresPermission(status.requiresPermission);
    };
    const refresh = () => {
      void bridge.getStatus().then(apply, () => undefined);
    };
    refresh();
    const unsubscribe = bridge.onStatusChange(apply);
    window.addEventListener("focus", refresh);
    return () => {
      active = false;
      unsubscribe();
      window.removeEventListener("focus", refresh);
    };
  }, [bridge]);

  /** Shows macOS's prompt if it was never answered, and starts the hook if allowed. */
  const request = useCallback(async () => {
    if (!bridge) return;
    try {
      const status = await bridge.requestPermissions();
      setRequiresPermission(status.requiresPermission);
    } catch {
      // The status stays as it was; the note keeps offering both ways.
    }
  }, [bridge]);

  /** After a denial macOS no longer prompts; its settings pane is the only way. */
  const openSettings = useCallback(async () => {
    await bridge?.openPermissionSettings?.().catch(() => undefined);
  }, [bridge]);

  return {
    requiresPermission,
    request,
    openSettings: bridge?.openPermissionSettings ? openSettings : undefined,
  };
}
