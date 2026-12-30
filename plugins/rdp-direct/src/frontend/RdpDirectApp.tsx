import React, {
  useCallback,
  useEffect,
  useImperativeHandle,
  useRef,
  useState,
} from "react";
import { useTranslation } from "@termix-ssh/plugin-sdk/frontend";
import { AlertCircle, RefreshCw } from "lucide-react";
import { Button } from "@termix-ssh/plugin-sdk/ui";

/**
 * A plugin has no core logger. What this writes is for whoever is working out
 * why a session looks the way it does, and the console is where they look.
 */
const statsLogger = {
  info: (message: string, context?: unknown) =>
    console.info(`[rdp-direct] ${message}`, context ?? ""),
  warn: (message: string, context?: unknown) =>
    console.warn(`[rdp-direct] ${message}`, context ?? ""),
  error: (message: string, context?: unknown) =>
    console.error(`[rdp-direct] ${message}`, context ?? ""),
};

/*
 * WebCodecs and AudioWorklet exist only in a secure context -- HTTPS, or
 * localhost. Over plain HTTP the session would connect, paint nothing and
 * explain nothing: the decoder constructor is simply undefined inside the
 * worker. Development happens on localhost, which is why this only shows up
 * once Termix is opened from another machine.
 *
 * Decided once, at load: a page does not change security context.
 */
const CAN_DECODE =
  typeof window !== "undefined" &&
  window.isSecureContext &&
  typeof VideoDecoder !== "undefined";
import type { PrintedDocument } from "./rdp-print.js";

/** Core's loader is not part of the plugin surface, and this is all of it. */
function Connecting({ message }: { message: string }) {
  return (
    <div className="flex flex-col items-center gap-3 text-muted-foreground">
      <div className="size-6 animate-spin rounded-full border-2 border-current border-t-transparent" />
      <span className="text-xs">{message}</span>
    </div>
  );
}

/*
 * Hosts without H.264 are the ordinary case for a server, and the setting that
 * changes it is not the viewer's to make on most of them. So the notice about
 * it is worth reading once, not at every session. Kept per browser.
 */
const HIDE_NO_H264_KEY = "termix-rdp-direct-hide-no-h264";

function isNoH264Hidden(): boolean {
  try {
    return localStorage.getItem(HIDE_NO_H264_KEY) === "1";
  } catch {
    return false;
  }
}

function hideNoH264(): void {
  try {
    localStorage.setItem(HIDE_NO_H264_KEY, "1");
  } catch {
    // Storage can be blocked; the notice is then dismissed for this session.
  }
}

interface Notice {
  key: string;
  text: string;
  action?: { label: string; run: () => void };
}

/**
 * Hands a printed document to the browser's own save dialog.
 *
 * The object URL is released on the next turn rather than immediately: the
 * click has only been queued when this returns, and revoking before the
 * browser reads it cancels the download.
 */
function saveDocument(document_: PrintedDocument) {
  const url = URL.createObjectURL(
    new Blob([document_.bytes], { type: "application/pdf" }),
  );
  const link = document.createElement("a");
  link.href = url;
  link.download = document_.name;
  document.body.appendChild(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 0);
}
import {
  connectRdpDirect,
  type RdpDirectHandle,
  type RdpDirectState,
} from "./rdp-direct-client.js";

interface RdpDirectAppProps {
  hostId?: string;
  hostName?: string;
  tabId?: string;
  isVisible?: boolean;
  /**
   * Where to connect, asked for when a session starts rather than held: core
   * mints it with the subprotocols that carry the session, and one minted at
   * mount would be stale by the time someone reconnects.
   */
  getWsTarget: () => Promise<{ url: string; protocols?: string[] } | null>;
}

export interface RdpDirectAppHandle {
  disconnect: () => void;
  isConnected: () => boolean;
  reconnect: () => void;
}

/**
 * Experimental direct RDP renderer: H.264 from FreeRDP straight into a
 * WebCodecs decoder, painted on an OffscreenCanvas in a worker. guacd is not
 * involved, and neither is guacamole-common-js.
 */
const RdpDirectApp = React.forwardRef<RdpDirectAppHandle, RdpDirectAppProps>(
  function RdpDirectApp({ hostId, getWsTarget }, ref) {
    const { t } = useTranslation();
    const surfaceRef = useRef<HTMLDivElement>(null);
    const sessionRef = useRef<RdpDirectHandle | null>(null);
    const [state, setState] = useState<RdpDirectState>("connecting");
    const [detail, setDetail] = useState<string | null>(null);
    const [attempt, setAttempt] = useState(0);
    // Only browsers that grant the keyboard lock can hand over reserved
    // shortcuts. Dismissed by the viewer, not on a timer: it explains why
    // Ctrl+W just closed a tab, which is worth reading at leisure.
    const [shortcutsEscape, setShortcutsEscape] = useState(false);
    const [noticeCode, setNoticeCode] = useState<string | null>(null);
    const [dismissed, setDismissed] = useState<Set<string>>(new Set());
    /* Documents the remote desktop printed, waiting to be saved. Kept until
       the viewer acts on them: a print that scrolls away unnoticed is a print
       that was lost, and they cannot be asked for again. */
    const [printed, setPrinted] = useState<PrintedDocument[]>([]);

    const dismiss = useCallback(
      (key: string) => setDismissed((prev) => new Set(prev).add(key)),
      [],
    );

    const numericHostId = hostId ? parseInt(hostId, 10) : NaN;

    /*
     * The tab hands a fresh getWsTarget on every render, and the shell
     * re-renders a tab when someone switches back to it. Depended on
     * directly, that closed the session and opened a new one each time.
     * The latest one is kept here instead, read when a session opens.
     */
    const getWsTargetRef = useRef(getWsTarget);
    useEffect(() => {
      getWsTargetRef.current = getWsTarget;
    }, [getWsTarget]);

    useEffect(() => {
      const surface = surfaceRef.current;
      if (!surface || !Number.isInteger(numericHostId)) return;

      setState("connecting");
      setDetail(null);

      if (!CAN_DECODE) {
        setState("failed");
        return;
      }

      let cancelled = false;
      let opened: RdpDirectHandle | null = null;
      const teardown = () => {
        cancelled = true;
        try {
          opened?.close();
        } catch {
          // Tearing down must not throw either.
        }
        opened = null;
        sessionRef.current = null;
      };

      void (async () => {
        const wsTarget = await getWsTargetRef.current().catch(() => null);
        if (cancelled) return;
        if (!wsTarget) {
          setState("failed");
          setDetail("No route to the Direct RDP session");
          return;
        }

        // This renderer is experimental and sits inside the same React tree as
        // everything else. An exception escaping here would unmount the whole
        // app, so a failure to even start is reported as a failed session.
        let session: RdpDirectHandle;
        try {
          session = connectRdpDirect({
            hostId: numericHostId,
            surface,
            wsTarget,
            onState: (next, message) => {
              setState(next);
              if (message) setDetail(message);
            },
            // The bridge logs the rate the server produced; this is the rate that
            // reached the canvas. Comparing the two is how a decoder falling
            // behind is told apart from a server that is simply slow.
            //
            // The numbers go in the message rather than the context: the logger
            // only renders a fixed set of context keys, so anything else is
            // silently dropped. Level is info because console.debug is hidden
            // unless the console is switched to verbose.
            onKeyboardLock: (lockState) => {
              setShortcutsEscape(
                lockState === "unsupported" || lockState === "refused",
              );
            },
            onNotice: setNoticeCode,
            onPrinted: (document) =>
              setPrinted((queue) => [...queue, document]),
            onStats: (stats) => {
              statsLogger.info(
                `Direct RDP painted ${stats.fps.toFixed(1)} fps ` +
                  `(${stats.painted} frames in ${Math.round(stats.elapsedMs)}ms, ` +
                  `${stats.decoded} total) ` +
                  `decoder=${stats.decoderState} drops=` +
                  `unconfigured:${stats.drops.unconfigured} ` +
                  `unparsed:${stats.drops.unparsed} ` +
                  `noKey:${stats.drops.noKey} ` +
                  `decodeError:${stats.drops.decodeError}`,
                { operation: "rdp_direct_stats", hostId: numericHostId },
              );
            },
          });
        } catch (error) {
          setState("failed");
          setDetail(error instanceof Error ? error.message : String(error));
          return;
        }

        if (cancelled) {
          // Unmounted while the address was being minted.
          try {
            session.close();
          } catch {
            // Tearing down must not throw either.
          }
          return;
        }

        opened = session;
        sessionRef.current = session;
        surface.focus();
      })();

      return teardown;
    }, [numericHostId, attempt]);

    const reconnect = useCallback(() => setAttempt((a) => a + 1), []);

    useImperativeHandle(ref, () => ({
      disconnect: () => {
        sessionRef.current?.close();
        sessionRef.current = null;
        setState("closed");
      },
      isConnected: () => state === "connected",
      reconnect,
    }));

    const failed = state === "failed" || state === "closed";

    const notices = [
      shortcutsEscape
        ? { key: "shortcuts", text: t("rdpDirect.shortcutsEscapeNotice") }
        : null,
      noticeCode === "no-h264" && !isNoH264Hidden()
        ? {
            key: "no-h264",
            text: t("rdpDirect.noH264"),
            action: {
              label: t("rdpDirect.dontShowAgain"),
              run: () => {
                hideNoH264();
                dismiss("no-h264");
              },
            },
          }
        : null,
      noticeCode === "server-decode"
        ? { key: "server-decode", text: t("rdpDirect.serverDecode") }
        : null,
      ...printed.map((document, index) => ({
        key: `print-${index}-${document.name}`,
        text: t("rdpDirect.printed", { name: document.name }),
        action: {
          label: t("rdpDirect.save"),
          run: () => saveDocument(document),
        },
      })),
    ].filter((n): n is Notice => n !== null && !dismissed.has(n.key));

    return (
      <div
        ref={surfaceRef}
        tabIndex={0}
        className="relative w-full h-full outline-none bg-background"
      >
        {/* Conditions the session survives. Both are dismissed by the viewer
            rather than on a timer: each explains something that already
            happened, or is about to, and is worth reading at leisure. */}
        {state === "connected" && notices.length > 0 && (
          <div className="absolute top-2 left-1/2 -translate-x-1/2 z-10 flex flex-col gap-2 max-w-lg">
            {notices.map(({ key, text, action }) => (
              /* Opaque on purpose. This sits over the remote desktop, which
                 is whatever the viewer happens to be looking at -- a white
                 page behind a translucent notice is a notice nobody can
                 read. */
              <div
                key={key}
                className="flex items-start gap-2 rounded-md border border-border bg-surface text-foreground px-3 py-2 shadow-md"
              >
                <AlertCircle className="size-4 shrink-0 mt-0.5 text-muted-foreground" />
                <p className="text-xs leading-relaxed">{text}</p>
                {action && (
                  <Button
                    variant="ghost"
                    size="sm"
                    className="h-6 px-2 -mt-0.5 shrink-0"
                    onClick={action.run}
                  >
                    {action.label}
                  </Button>
                )}
                <Button
                  variant="ghost"
                  size="sm"
                  className="h-6 px-2 -mt-0.5 shrink-0"
                  onClick={() => dismiss(key)}
                >
                  {t("rdpDirect.dismiss")}
                </Button>
              </div>
            ))}
          </div>
        )}

        {state !== "connected" && (
          <div className="absolute inset-0 flex flex-col items-center justify-center gap-4 bg-background">
            {failed ? (
              <>
                <AlertCircle
                  className="size-10"
                  style={{ color: "var(--foreground)" }}
                />
                <p
                  className="text-sm font-semibold"
                  style={{ color: "var(--foreground)" }}
                >
                  {t("rdpDirect.connectionFailed")}
                </p>
                {detail && (
                  <p className="text-xs max-w-md text-center text-muted-foreground">
                    {CAN_DECODE ? detail : t("rdpDirect.insecureContext")}
                  </p>
                )}
                <Button variant="outline" size="sm" onClick={reconnect}>
                  <RefreshCw className="size-4 mr-2" />
                  {t("rdpDirect.reconnect")}
                </Button>
              </>
            ) : (
              <Connecting message={t("rdpDirect.connecting")} />
            )}
          </div>
        )}
      </div>
    );
  },
);

export default RdpDirectApp;
