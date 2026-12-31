/**
 * When a session that broke is tried again, and when it is left alone.
 *
 * Only a session that worked comes back by itself: a first connection that
 * fails has its reason on screen, and repeating it would hide that.
 */

/** About two minutes in all, which is longer than a server takes to restart. */
const DELAYS_MS = [
  1000, 2000, 4000, 8000, 15000, 15000, 15000, 15000, 15000, 30000,
];

/** A session has to last this long before the next break counts from zero. */
export const STABLE_AFTER_MS = 30_000;

export function nextRetryDelay(attempt: number): number | null {
  return DELAYS_MS[attempt] ?? null;
}

export function shouldRetry(end: {
  lost: boolean;
  /** Whether this tab has shown the desktop before. */
  hadSession: boolean;
  attempt: number;
}): boolean {
  return end.lost && end.hadSession && nextRetryDelay(end.attempt) !== null;
}
