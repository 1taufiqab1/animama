// @vitest-environment happy-dom
import { act, useEffect } from "react";
import { createRoot, type Root } from "react-dom/client";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";

import { useDesktopShortcutPermission } from "./useDesktopShortcutPermission";

const status = (requiresPermission: boolean) => ({
  platform: "darwin",
  supported: true,
  enabled: true,
  requiresPermission,
  reason: null,
  error: null,
});

const bridge = vi.hoisted(() => ({
  requiresPermission: true,
  getStatus: vi.fn(),
  requestPermissions: vi.fn(),
  openPermissionSettings: vi.fn(() => Promise.resolve()),
}));

// The provider hands out one stable platform object, as the app's does.
const platform = vi.hoisted(() => ({
  kind: "desktop",
  isDesktop: true,
  os: "darwin",
  desktopBridge: {
    shortcuts: {
      getStatus: () => bridge.getStatus(),
      requestPermissions: () => bridge.requestPermissions(),
      openPermissionSettings: () => bridge.openPermissionSettings(),
      onStatusChange: () => () => undefined,
    },
  },
}));
vi.mock("@/platform/RuntimePlatformProvider", () => ({
  useRuntimePlatform: () => platform,
}));

// The latest hook result, published after each render.
const latest: { current?: ReturnType<typeof useDesktopShortcutPermission> } =
  {};
function Probe() {
  const value = useDesktopShortcutPermission();
  useEffect(() => {
    latest.current = value;
  });
  return null;
}
const result = () => latest.current!;

let root: Root;

describe("useDesktopShortcutPermission", () => {
  beforeEach(async () => {
    bridge.requiresPermission = true;
    bridge.getStatus.mockImplementation(() =>
      Promise.resolve(status(bridge.requiresPermission)),
    );
    bridge.requestPermissions.mockImplementation(() =>
      Promise.resolve(status(bridge.requiresPermission)),
    );
    root = createRoot(document.createElement("div"));
    await act(async () => root.render(<Probe />));
  });

  afterEach(() => {
    act(() => root.unmount());
    vi.clearAllMocks();
  });

  it("reports a missing permission and offers both ways to grant it", () => {
    expect(result().requiresPermission).toBe(true);
    expect(result().openSettings).toBeTypeOf("function");
  });

  it("rechecks when the window regains focus after System Settings", async () => {
    bridge.requiresPermission = false;

    await act(async () => {
      window.dispatchEvent(new Event("focus"));
    });

    expect(result().requiresPermission).toBe(false);
  });

  it("updates after Allow and opens Input Monitoring settings on request", async () => {
    bridge.requiresPermission = false;
    await act(() => result().request());
    expect(result().requiresPermission).toBe(false);

    await act(() => result().openSettings!());
    expect(bridge.openPermissionSettings).toHaveBeenCalledTimes(1);
  });
});
