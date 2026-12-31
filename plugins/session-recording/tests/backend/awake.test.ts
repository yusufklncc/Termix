import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { createAwakeKeeper, RESUMABLE_MS } from "../../src/backend/awake";

const keepAwake = vi.fn();
const last = () => keepAwake.mock.calls.at(-1)?.[1];

beforeEach(() => {
  vi.useFakeTimers();
  keepAwake.mockClear();
});
afterEach(() => vi.useRealTimers());

const keeper = () => createAwakeKeeper({ schedule: { keepAwake } } as never);

describe("the process that holds the recordings", () => {
  it("may stop while nothing is recorded", () => {
    keeper();
    expect(keepAwake.mock.calls).toEqual([["recordings", false]]);
  });

  it("stays for a recording nobody has typed in for hours", () => {
    keeper()();
    vi.advanceTimersByTime(48 * 60 * 60 * 1000);
    expect(last()).toBe(true);
    // Said once, not with every line that is recorded.
    expect(keepAwake).toHaveBeenCalledTimes(2);
  });

  it("stays while a closed one can still be picked up, then may stop", () => {
    const recording = keeper()();
    recording.closed();
    vi.advanceTimersByTime(RESUMABLE_MS - 1);
    expect(last()).toBe(true);
    vi.advanceTimersByTime(1);
    expect(last()).toBe(false);
  });

  it("stays when a closed one goes on", () => {
    const recording = keeper()();
    recording.closed();
    recording.touch();
    vi.advanceTimersByTime(RESUMABLE_MS * 2);
    expect(last()).toBe(true);
  });

  it("waits for the last of several", () => {
    const start = keeper();
    const first = start();
    const second = start();
    first.discarded();
    expect(last()).toBe(true);
    second.discarded();
    expect(last()).toBe(false);
  });

  it("works on a core that does not know about it", () => {
    const start = createAwakeKeeper({ schedule: {} } as never);
    expect(() => start().closed()).not.toThrow();
  });
});
