/**
 * A session that broke comes back by itself, and one that was refused does not.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  act,
  cleanup,
  fireEvent,
  render,
  screen,
} from "@testing-library/react";

interface Options {
  trustCertificate?: string;
  onState(state: string, detail?: string, lost?: boolean): void;
  onCertificateChanged(change: object): void;
}
const sessions = vi.hoisted(() => [] as unknown[]);

vi.mock("../../src/frontend/rdp-direct-client", () => ({
  connectRdpDirect: (options: unknown) => {
    sessions.push(options);
    return { close: vi.fn() };
  },
}));
vi.mock("@termix-ssh/plugin-sdk/frontend", async (importOriginal) => ({
  ...(await importOriginal<object>()),
  useTranslation: () => ({ t: (key: string) => key }),
}));
vi.stubGlobal("VideoDecoder", class {});
Object.defineProperty(window, "isSecureContext", { value: true });

const { default: RdpDirectApp } =
  await import("../../src/frontend/RdpDirectApp");

const latest = () => sessions[sessions.length - 1] as Options;
const wait = (ms: number) => act(() => vi.advanceTimersByTimeAsync(ms));
const say = (...args: Parameters<Options["onState"]>) =>
  act(async () => latest().onState(...args));

let getWsTarget: ReturnType<typeof vi.fn>;

beforeEach(async () => {
  vi.useFakeTimers();
  sessions.length = 0;
  getWsTarget = vi.fn(async () => ({ url: "wss://termix.test/x" }));
  render(<RdpDirectApp hostId="7" getWsTarget={getWsTarget as never} />);
  await wait(0);
});
afterEach(() => {
  cleanup();
  vi.useRealTimers();
});

describe("a Direct RDP session that ends", () => {
  it("is tried again after a break, waiting longer each time", async () => {
    await say("connected");
    await say("failed", "gone", true);
    expect(screen.getByText("rdpDirect.reconnecting")).toBeTruthy();
    await wait(1000);
    expect(sessions).toHaveLength(2);
    await say("failed", "still gone", true);
    await wait(1000);
    expect(sessions).toHaveLength(2);
    await wait(1000);
    expect(sessions).toHaveLength(3);
  });

  it("gives up in the end and says why", async () => {
    await say("connected");
    for (let i = 0; i < 11; i++) {
      await say("failed", "gone", true);
      await wait(30_000);
    }
    expect(sessions).toHaveLength(11);
    expect(screen.getByText("gone")).toBeTruthy();
  });

  it("is left alone when it was refused, or never worked", async () => {
    await say("failed", "unreachable", true);
    await wait(60_000);
    expect(sessions).toHaveLength(1);
    expect(screen.getByText("unreachable")).toBeTruthy();
  });

  it("is left alone when the server ended it", async () => {
    await say("connected");
    await say("failed", "signed out", false);
    await wait(60_000);
    expect(sessions).toHaveLength(1);
  });

  it("comes back when Termix itself was away", async () => {
    await say("connected");
    getWsTarget.mockRejectedValueOnce(new Error("down"));
    await say("closed", "websocket closed (1006)", true);
    await wait(1000);
    expect(sessions).toHaveLength(1);
    await wait(2000);
    expect(sessions).toHaveLength(2);
  });

  it("stops when the viewer says so", async () => {
    await say("connected");
    await say("failed", "gone", true);
    fireEvent.click(screen.getByText("rdpDirect.stopReconnecting"));
    await wait(60_000);
    expect(sessions).toHaveLength(1);
  });

  it("connects to a changed certificate only once it is agreed to", async () => {
    await act(async () =>
      latest().onCertificateChanged({
        fingerprint: "new",
        expected: "old",
        subject: "CN=win",
        issuer: "CN=win",
      }),
    );
    await say("failed", "certificate changed", false);
    expect(screen.getByText("old")).toBeTruthy();
    expect(screen.getByText("new")).toBeTruthy();
    await wait(60_000);
    expect(sessions).toHaveLength(1);
    fireEvent.click(screen.getByText("rdpDirect.certificateTrust"));
    await wait(0);
    expect(sessions).toHaveLength(2);
    expect(latest().trustCertificate).toBe("new");
  });
});
