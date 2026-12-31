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

/**
 * The host is not the one it was last time.
 *
 * Nothing has been sent to it yet, the password included. The usual reason is
 * harmless -- Windows renews its own certificate, a server was reinstalled --
 * and the other one is someone standing in between, so the viewer decides.
 */
function CertificateChanged({
  change,
  onTrust,
}: {
  change: CertificateChange;
  onTrust: () => void;
}) {
  const { t } = useTranslation();
  const rows = [
    [t("rdpDirect.certificateBefore"), change.expected],
    [t("rdpDirect.certificateNow"), change.fingerprint],
    [t("rdpDirect.certificateSubject"), change.subject],
  ];
  return (
    <div className="flex max-w-xl flex-col items-center gap-4 px-4 text-center">
      <AlertCircle className="size-10 text-destructive" />
      <p className="text-sm font-semibold text-foreground">
        {t("rdpDirect.certificateChanged")}
      </p>
      <p className="text-xs text-muted-foreground">
        {t("rdpDirect.certificateChangedHint")}
      </p>
      <dl className="w-full space-y-2 text-left text-xs">
        {rows.map(([label, value]) => (
          <div key={label}>
            <dt className="text-muted-foreground">{label}</dt>
            <dd className="font-mono break-all text-foreground">{value}</dd>
          </div>
        ))}
      </dl>
      <Button variant="outline" size="sm" onClick={onTrust}>
        {t("rdpDirect.certificateTrust")}
      </Button>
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
  dismissLabel?: string;
  onDismiss?: () => void;
}

/** How long a note about copied files stays when nothing more happens. */
const FILE_NOTE_MS: Record<FileActivity["kind"], number> = {
  available: 60_000,
  saving: 0,
  "save-failed": 20_000,
  offered: 12_000,
  sending: 15_000,
  "not-offered": 20_000,
  "paste-hint": 15_000,
  unavailable: 15_000,
};

function formatBytes(bytes: number): string {
  const units = ["B", "KB", "MB", "GB"];
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit++;
  }
  return `${unit === 0 ? value : value.toFixed(1)} ${units[unit]}`;
}

function saveDocument(document_: PrintedDocument) {
  saveFile({
    name: document_.name,
    data: new Blob([document_.bytes], { type: "application/pdf" }),
  });
}

/**
 * Hands a file to the browser's own save dialog.
 *
 * The object URL outlives the click by a while: the download has only been
 * queued when this returns, and revoking before the browser has read a large
 * one cancels it.
 */
function saveFile(document_: SavedFile) {
  const url = URL.createObjectURL(document_.data);
  const link = document.createElement("a");
  link.href = url;
  link.download = document_.name;
  document.body.appendChild(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 60_000);
}
import {
  connectRdpDirect,
  type CertificateChange,
  type RdpDirectHandle,
  type RdpDirectState,
} from "./rdp-direct-client.js";
import type { FileActivity, SavedFile } from "./rdp-files.js";
import {
  nextRetryDelay,
  shouldRetry,
  STABLE_AFTER_MS,
} from "./reconnect-policy.js";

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
    /* The connection broke and is being tried again; which try this is. */
    const [retrying, setRetrying] = useState<number | null>(null);
    const [certificate, setCertificate] = useState<CertificateChange | null>(
      null,
    );
    const trustRef = useRef<string | undefined>(undefined);
    const hadSessionRef = useRef(false);
    const triesRef = useRef(0);
    const retryTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
    /* Documents the remote desktop printed, waiting to be saved. Kept until
       the viewer acts on them: a print that scrolls away unnoticed is a print
       that was lost, and they cannot be asked for again. */
    const [files, setFiles] = useState<FileActivity | null>(null);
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

    // Another host is another session: nothing of the last one carries over.
    useEffect(() => {
      hadSessionRef.current = false;
      triesRef.current = 0;
      trustRef.current = undefined;
      setRetrying(null);
      setCertificate(null);
    }, [numericHostId]);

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
      let stableTimer: ReturnType<typeof setTimeout> | null = null;
      const teardown = () => {
        cancelled = true;
        if (retryTimerRef.current !== null) clearTimeout(retryTimerRef.current);
        retryTimerRef.current = null;
        if (stableTimer !== null) clearTimeout(stableTimer);
        try {
          opened?.close();
        } catch {
          // Tearing down must not throw either.
        }
        opened = null;
        sessionRef.current = null;
      };

      /* Whether the session is being tried again rather than over. */
      const tryAgain = (lost: boolean): boolean => {
        const tries = triesRef.current;
        if (
          !shouldRetry({
            lost,
            hadSession: hadSessionRef.current,
            attempt: tries,
          })
        )
          return false;
        triesRef.current = tries + 1;
        setRetrying(tries + 1);
        setState("connecting");
        retryTimerRef.current = setTimeout(
          () => setAttempt((a) => a + 1),
          nextRetryDelay(tries) ?? 0,
        );
        return true;
      };

      void (async () => {
        const wsTarget = await getWsTargetRef.current().catch(() => null);
        if (cancelled) return;
        if (!wsTarget) {
          // Termix itself restarting is one of the ways a session breaks.
          if (tryAgain(true)) return;
          setRetrying(null);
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
            trustCertificate: trustRef.current,
            onCertificateChanged: setCertificate,
            onState: (next, message, lost = false) => {
              if (next === "connected") {
                hadSessionRef.current = true;
                setRetrying(null);
                stableTimer ??= setTimeout(() => {
                  triesRef.current = 0;
                }, STABLE_AFTER_MS);
              }
              const ended = next === "failed" || next === "closed";
              if (ended && stableTimer !== null) clearTimeout(stableTimer);
              if (ended && tryAgain(lost)) return;
              if (ended) setRetrying(null);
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
            onFiles: setFiles,
            onFileSaved: saveFile,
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
        // A session coming back on its own must not take the keyboard from
        // whatever the viewer went on with, such as a terminal beside it.
        const focused = document.activeElement;
        if (
          triesRef.current === 0 ||
          !focused ||
          focused === document.body ||
          surface.contains(focused)
        )
          surface.focus();
      })();

      return () => {
        teardown();
        setFiles(null);
      };
    }, [numericHostId, attempt]);

    useEffect(() => {
      const stays = files ? FILE_NOTE_MS[files.kind] : 0;
      if (!stays) return;
      const timer = setTimeout(() => sessionRef.current?.dismissFiles(), stays);
      return () => clearTimeout(timer);
    }, [files]);

    const reconnect = useCallback(() => {
      triesRef.current = 0;
      setCertificate(null);
      setAttempt((a) => a + 1);
    }, []);

    const trustNewCertificate = useCallback(() => {
      if (!certificate) return;
      trustRef.current = certificate.fingerprint;
      reconnect();
    }, [certificate, reconnect]);

    const stopRetrying = useCallback(() => {
      sessionRef.current?.close();
      sessionRef.current = null;
      setRetrying(null);
      setState("closed");
      if (retryTimerRef.current !== null) clearTimeout(retryTimerRef.current);
      retryTimerRef.current = null;
    }, []);

    useImperativeHandle(ref, () => ({
      disconnect: () => {
        stopRetrying();
      },
      isConnected: () => state === "connected",
      reconnect,
    }));

    const failed = state === "failed" || state === "closed";

    const fileNotice = (activity: FileActivity): Notice => {
      const [first = "", second, ...rest] = activity.names;
      const shown = second ? `${first}, ${second}` : first;
      const names =
        rest.length > 0
          ? t("rdpDirect.filesMore", { names: shown, count: rest.length })
          : shown;
      const notice = {
        key: "files",
        onDismiss: () => sessionRef.current?.dismissFiles(),
      };
      switch (activity.kind) {
        case "available":
          return {
            ...notice,
            text: t("rdpDirect.filesAvailable", {
              names,
              size: formatBytes(activity.bytes),
            }),
            action: {
              label: t("rdpDirect.save"),
              run: () => sessionRef.current?.saveFiles(),
            },
          };
        case "saving":
          return {
            ...notice,
            text: t("rdpDirect.filesSaving", {
              names,
              percent: activity.percent,
            }),
            dismissLabel: t("rdpDirect.filesCancel"),
          };
        case "save-failed":
          return {
            ...notice,
            text: activity.tooLarge
              ? t("rdpDirect.filesTooLarge", { names })
              : t("rdpDirect.filesSaveFailed", { names }),
          };
        case "offered":
          return { ...notice, text: t("rdpDirect.filesOffered", { names }) };
        case "sending":
          return {
            ...notice,
            text: t("rdpDirect.filesSending", {
              names,
              percent: activity.percent,
            }),
          };
        case "unavailable":
          return { ...notice, text: t("rdpDirect.filesUnavailable") };
        case "paste-hint":
          return { ...notice, text: t("rdpDirect.filesPasteHint") };
        case "not-offered":
          return { ...notice, text: t("rdpDirect.filesNotOffered", { names }) };
      }
    };

    const all: (Notice | null)[] = [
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
    ];
    const notices = all.filter(
      (n): n is Notice => n !== null && !dismissed.has(n.key),
    );
    if (files) notices.push(fileNotice(files));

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
            {notices.map(({ key, text, action, dismissLabel, onDismiss }) => (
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
                  onClick={onDismiss ?? (() => dismiss(key))}
                >
                  {dismissLabel ?? t("rdpDirect.dismiss")}
                </Button>
              </div>
            ))}
          </div>
        )}

        {state !== "connected" && (
          <div className="absolute inset-0 flex flex-col items-center justify-center gap-4 bg-background">
            {failed && certificate ? (
              <CertificateChanged
                change={certificate}
                onTrust={trustNewCertificate}
              />
            ) : failed ? (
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
              <>
                <Connecting
                  message={
                    retrying === null
                      ? t("rdpDirect.connecting")
                      : t("rdpDirect.reconnecting", { attempt: retrying })
                  }
                />
                {retrying !== null && (
                  <Button variant="outline" size="sm" onClick={stopRetrying}>
                    {t("rdpDirect.stopReconnecting")}
                  </Button>
                )}
              </>
            )}
          </div>
        )}
      </div>
    );
  },
);

export default RdpDirectApp;
