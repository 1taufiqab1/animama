// @vitest-environment happy-dom
import { act } from "react";
import { createRoot, type Root } from "react-dom/client";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";

import { defaultDesktopShortcuts } from "@/lib/settings/desktop-shortcuts";
import { INPUT_MONITORING_REQUESTED_KEY } from "./useDesktopShortcutPermission";
import { useDesktopVoiceShortcuts } from "./useDesktopVoiceShortcuts";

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
  configure: vi.fn(),
  setContext: vi.fn(),
  requestPermissions: vi.fn(),
}));
const toast = vi.hoisted(() => ({ info: vi.fn(), error: vi.fn() }));
vi.mock("sonner", () => ({ toast }));

// The provider hands out one stable platform object, as the app's does.
const platform = vi.hoisted(() => ({
  kind: "desktop",
  isDesktop: true,
  os: "darwin",
  desktopBridge: {
    shortcuts: {
      configure: (...args: unknown[]) => bridge.configure(...args),
      setContext: (...args: unknown[]) => bridge.setContext(...args),
      requestPermissions: () => bridge.requestPermissions(),
      onEvent: () => () => undefined,
      onStatusChange: () => () => undefined,
    },
  },
}));
vi.mock("@/platform/RuntimePlatformProvider", () => ({
  useRuntimePlatform: () => platform,
}));

const noop = () => undefined;
const shortcuts = defaultDesktopShortcuts("darwin");

function Probe({ voiceModeActive }: { voiceModeActive: boolean }) {
  useDesktopVoiceShortcuts({
    shortcuts,
    voiceModeAvailable: true,
    voiceModeActive,
    isVoiceMicMuted: true,
    ttsAudioActive: false,
    onToggleDictation: noop,
    onToggleVoiceMode: noop,
    onToggleVoiceMute: noop,
    onMuteVoiceMic: noop,
    onUnmuteVoiceMic: noop,
    onSkipTts: noop,
  });
  return null;
}

let container: HTMLDivElement;
let root: Root;

async function render(voiceModeActive: boolean) {
  await act(async () => {
    root.render(<Probe voiceModeActive={voiceModeActive} />);
  });
}

describe("useDesktopVoiceShortcuts Input Monitoring request", () => {
  beforeEach(() => {
    localStorage.clear();
    bridge.requiresPermission = true;
    bridge.configure.mockImplementation(() =>
      Promise.resolve(status(bridge.requiresPermission)),
    );
    bridge.setContext.mockImplementation(() =>
      Promise.resolve(status(bridge.requiresPermission)),
    );
    bridge.requestPermissions.mockImplementation(() =>
      Promise.resolve(status(bridge.requiresPermission)),
    );
    container = document.createElement("div");
    root = createRoot(container);
  });

  afterEach(() => {
    act(() => root.unmount());
    vi.clearAllMocks();
  });

  it("does not ask when the window opens without Voice Mode", async () => {
    await render(false);

    expect(bridge.configure).toHaveBeenCalled();
    expect(bridge.requestPermissions).not.toHaveBeenCalled();
    expect(toast.info).not.toHaveBeenCalled();
  });

  it("asks once, with an explanation, when Voice Mode first starts", async () => {
    await render(false);
    await render(true);

    expect(bridge.requestPermissions).toHaveBeenCalledTimes(1);
    expect(toast.info).toHaveBeenCalledTimes(1);
    expect(localStorage.getItem(INPUT_MONITORING_REQUESTED_KEY)).toBe("1");

    await render(false);
    await render(true);

    expect(bridge.requestPermissions).toHaveBeenCalledTimes(1);
  });

  it("stays quiet in later sessions after asking once", async () => {
    localStorage.setItem(INPUT_MONITORING_REQUESTED_KEY, "1");

    await render(true);

    expect(bridge.requestPermissions).not.toHaveBeenCalled();
    expect(toast.info).not.toHaveBeenCalled();
  });

  it("does not ask when the permission is already granted", async () => {
    bridge.requiresPermission = false;

    await render(true);

    expect(bridge.requestPermissions).not.toHaveBeenCalled();
    expect(localStorage.getItem(INPUT_MONITORING_REQUESTED_KEY)).toBeNull();
  });
});
