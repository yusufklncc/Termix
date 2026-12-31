import type { PluginContext } from "@termix-ssh/plugin-sdk/backend";

const REASON = "recordings";

/**
 * How long a recording may still be continued after it was closed.
 *
 * A terminal closes its recording when the tab goes away, but the session
 * lives on for a while and picks the same recording up when the viewer comes
 * back. Nothing says when that is no longer possible, and how long it is
 * depends on the server's settings.
 */
export const RESUMABLE_MS = 24 * 60 * 60 * 1000;

/**
 * Keeps this plugin's process running while something is being recorded.
 *
 * The recording lives in this process, as an open sink the terminal holds a
 * reference to. Core stops a plugin nobody has called for ten minutes, and a
 * terminal nobody types in calls nothing: the process went, the sink with it,
 * and everything typed afterwards was lost while the terminal still said that
 * it was being recorded.
 */
export function createAwakeKeeper(ctx: Pick<PluginContext, "schedule">) {
  const open = new Set<symbol>();
  const resumable = new Map<symbol, ReturnType<typeof setTimeout>>();
  let awake: boolean | null = null;

  const update = () => {
    const needed = open.size > 0 || resumable.size > 0;
    if (needed === awake) return;
    awake = needed;
    // Not on cores before plugin API 2.9, which do not stop plugins either.
    ctx.schedule.keepAwake?.(REASON, needed);
  };
  const forget = (id: symbol) => {
    clearTimeout(resumable.get(id));
    resumable.delete(id);
  };
  // What an earlier process was recording ended with it.
  update();

  return () => {
    const id = Symbol("recording");
    const touch = () => {
      forget(id);
      open.add(id);
      update();
    };
    touch();
    return {
      touch,
      closed() {
        forget(id);
        open.delete(id);
        const timer = setTimeout(() => {
          resumable.delete(id);
          update();
        }, RESUMABLE_MS);
        timer.unref?.();
        resumable.set(id, timer);
        update();
      },
      discarded() {
        forget(id);
        open.delete(id);
        update();
      },
    };
  };
}
