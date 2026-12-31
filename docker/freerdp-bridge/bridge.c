/*
 * Termix RDP bridge — FreeRDP 3 to binary wire format.
 *
 * Copyright 2026 Termix contributors
 * Licensed under the Apache License, Version 2.0
 *
 * Takes the H.264 bitstream out of the RDP graphics pipeline and forwards it
 * untouched. FreeRDP parses only the AVC420 metablock and hands the bitstream
 * to RdpgfxClientContext::SurfaceCommand through cmd->extra; the decode that
 * would normally follow lives in the GDI implementation, which this program
 * deliberately never installs. Nothing here decodes or re-encodes a frame.
 *
 * One process per session: the listener forks on accept, so a crash inside
 * FreeRDP takes down that session alone.
 *
 * Wire format: see WIRE_FORMAT.md
 */

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/graphics.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>
#include <zlib.h>
#include <webp/encode.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/client/disp.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/error.h>
#include <winpr/string.h>
#include <freerdp/settings.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#define TAG "termix-rdp-bridge"

#define DEFAULT_PORT 3390
#define MAX_FRAME_PAYLOAD (16u * 1024u * 1024u)

/* Past this a print job is a runaway rather than a document, and holding
 * it would make the printer's problem the bridge's memory. */
#define MAX_PRINT_JOB_BYTES (256u * 1024u * 1024u)

#define MAX_CLIPBOARD_BYTES (2u * 1024u * 1024u)
/* A picture is uncompressed on the clipboard: an 8K screen is this much. */
#define MAX_CLIPBOARD_IMAGE_BYTES (128u * 1024u * 1024u)
/* Files offered or listed at once; the name is a fixed 260 characters each. */
#define MAX_CLIPBOARD_FILES 1000u
#define MAX_PINNED_OFFERS 16u
#define MAX_AWAITED 8u
/* Our id for the format; what counts is the name announced with it. */
#define FILE_LIST_FORMAT_ID 0xC0A1u
#define FILE_LIST_FORMAT_NAME "FileGroupDescriptorW"

/* A PDF is routinely larger than one wire frame, so it goes in pieces. */
#define PRINT_CHUNK_BYTES (4u * 1024u * 1024u)

/*
 * How often the fallback may paint, and how many surfaces it tracks while it
 * waits.
 *
 * Raw pixels are enormous -- a full-screen update on a 850x1338 desktop is
 * 4.5 MB, and a server redrawing at 30 Hz would ask this path for 136 MB/s.
 * Nothing downstream can take that: the browser tab stops answering, which
 * stops input, which looks exactly like a frozen session.
 *
 * So a large dirty region is accumulated and paid out on a clock. Coalescing is
 * why this is a delay rather than a loss -- two updates to the same pixels
 * before a flush cost one copy of them, and the viewer sees the later state.
 *
 * A small one is not worth delaying. A caret blinking, a character appearing,
 * a menu highlight following the pointer: these are a few kilobytes, they are
 * what the session feels like, and holding them back to protect a budget they
 * do not threaten only adds latency. So the clock applies above a budget and
 * not below it.
 */
#define FALLBACK_FLUSH_MS 16u
#define FLUSH_NOW_BYTES (192u * 1024u)
#define MAX_TRACKED_SURFACES 8u

/*
 * How far ahead of the browser the fallback may run.
 *
 * The clock alone assumes the link keeps up. When it does not, everything sent
 * queues somewhere between here and the tab, and the viewer watches the past.
 * So each large flush is followed by a FEND of this side's own, which the
 * browser acknowledges like any other, and only this many may be unanswered.
 * What is held back keeps coalescing, so a slow link gets fewer, later states
 * rather than all of them late.
 *
 * A client that never answers -- a recording has none -- must not stop the
 * picture, so an unanswered flush counts for a limited time only.
 */
#define MAX_FLUSHES_IN_FLIGHT 3u
#define FLUSH_ACK_TIMEOUT_MS 500u
#define FLUSH_FRAME_BIT 0x80000000u

/* Frames remembered until the browser says it painted them. */
#define FRAME_MARKS 64u

/* Two updates further apart than this were not one movement. */
#define MOVING_GAP_MS 250u

/* The unit in which a dirty region is compared with what the browser shows. */
#define DIFF_TILE 32u
/* A copy smaller than this is not worth a frame of its own. */
#define MIN_COPY_PIXELS 4096u

typedef struct
{
	UINT16 id;
	BOOL used;
	REGION16 region;
} pendingSurface;

typedef struct
{
	rdpContext context;

	int sock;
	pthread_mutex_t writeLock;

	RdpgfxClientContext* gfx;

	UINT32 desktopWidth;
	UINT32 desktopHeight;
	UINT32 frameCount;

	/* Surface commands per codec id, indexed by the id itself. RDPGFX ids stop
	 * at 0x0F, so this covers every one of them without a lookup. A server
	 * mixes codecs freely -- knowing the mix is what says whether the
	 * passthrough is carrying the session or only a corner of it. */
	UINT32 codecCounts[16];
	/* What each codec's own bitstream weighs before this side decodes it. A
	 * client that could decode these itself would pay this instead of the
	 * pixels, so it is the ceiling on what moving the decode is worth. */
	UINT64 codecBytes[16];
	UINT32 codecOther;
	/* AVC444 auxiliary (chroma) views sent for decoding only, never painted. */
	UINT32 auxDecodeOnly;

	/* Input is written from the reader thread; only ever read for logging. */
	UINT32 keyEvents;
	UINT32 pointerEvents;
	UINT32 inputRejected;

	UINT32 cursorsSent;
	UINT32 rectsSent;
	/* What each path actually costs on the wire, which is the only way to say
	 * whether the expensive one is worth optimising further. */
	UINT64 avcBytes;
	UINT64 rectBytesRaw;
	UINT64 rectBytesSent;
	UINT64 audioBytes;

	/* The print job being collected, if any. PostScript on the way in, a PDF on
	 * the way out; see termix_print_write. */
	BYTE* printJob;
	size_t printJobSize;
	size_t printJobCapacity;
	unsigned printJobId;
	UINT32 printJobsSent;

	/* What the fallback still owes the viewer, and when it last paid. */
	pendingSurface pending[MAX_TRACKED_SURFACES];
	UINT64 lastFlushTick;
	/* Large flushes sent, and the newest one the browser answered. The second
	 * is written by the reader thread. */
	UINT32 flushSeq;
	UINT32 flushAcked;
	/* Pending regions, the shadow and the surfaces they are read from are used
	 * by the graphics channel's thread and by the session loop. */
	pthread_mutex_t paintLock;

	/*
	 * What the browser's canvas shows, as RGBA.
	 *
	 * Windows repaints far more than changes: a list that scrolled by a line,
	 * a progressive pass over a region that was already right. Comparing with
	 * what was last sent is what tells the two apart. Zeroed is a cleared
	 * canvas, and no desktop pixel is transparent, so a fresh one differs from
	 * everything.
	 *
	 * Meaningless once the browser paints H.264 itself: this side has no
	 * pixels for those. diffing() is what says whether it may be used.
	 */
	BYTE* shadow;
	UINT32 shadowWidth;
	UINT32 shadowHeight;
	/* Scratch for the region being compared. */
	BYTE* scratch;
	size_t scratchSize;
	/* FALLBACK_FLUSH_MS, or what BRIDGE_FLUSH_MS asks for instead. */
	UINT32 flushMs;
	/* Something was sent that no FEND has followed yet, so the browser holds
	 * it, and how much of what is pending a copy already took care of. */
	BOOL unshown;
	UINT64 copiedBytes;

	/* When each of the last frames left, to time the browser's answer. The
	 * reader thread takes them out again. */
	pthread_mutex_t marksLock;
	struct
	{
		UINT32 id;
		UINT64 sent;
	} marks[FRAME_MARKS];
	UINT32 nextMark;
	UINT32 framesPainted;
	UINT64 paintDelaySum;
	UINT64 paintDelayMax;
	UINT64 lastPaintTick;
	UINT64 longestPaintGap;
	/* Whether this browser understands CPYR. */
	BOOL copyRects;
	BOOL avcSeen;
	/* Frames in which the server changed something outside the H.264, for the
	 * log: see tx_EndFrame. */
	UINT32 updatesSeen;
	UINT64 lastUpdateTick;
	UINT64 longestGap;
	UINT32 copiesSent;
	UINT32 copiesOffered;
	UINT64 unchangedBytes;
	/* Set when the browser reports it cannot decode this stream. From then on
	 * the GDI decodes everything and pixels are sent instead. */
	BOOL serverDecode;

	/* 0 leaves the choice to the content. Above it, every region is encoded
	 * at this WebP quality -- a link where 24x matters more than glyphs. */
	UINT32 rectQuality;
	/* Set to keep every region lossless, whatever it holds. */
	BOOL losslessOnly;
	/* Whether this session's host asked for a printer. */
	BOOL wantPrinter;
	UINT32 rectsLossy;

	/* The channel that lets the desktop change size mid-session. Usable once
	 * the server has said what it allows, which it does on its own thread. */
	pthread_mutex_t dispLock;
	DispClientContext* disp;
	BOOL dispReady;
	UINT32 wantedWidth;
	UINT32 wantedHeight;

	/* The certificate this host is expected to show, as SHA-256 in hex. Empty
	 * when nobody has seen one yet. */
	char certExpected[65];
	BOOL certRefused;

	/* Clipboard. `outgoing` is what the browser last copied, held until the
	 * server asks for it -- RDP pushes a format list first and pulls the bytes
	 * only if something actually pastes. */
	CliprdrClientContext* cliprdr;
	char* outgoingClipboard;
	pthread_mutex_t clipboardLock;

	/* Files. Only names and sizes are held here; their bytes stay where they
	 * are until the side that pastes asks for a piece of them. */
	BOOL wantFiles;
	/* What the server allows, once it has said so. */
	BOOL serverFiles;
	BOOL serverLocks;
	/* The browser's files, serialised the way the server will ask for them. */
	BYTE* offeredFiles;
	UINT32 offeredFilesLength;
	UINT32 offerId;
	/* A server that is pasting pins what it pastes, so that the browser may
	 * copy something else meanwhile. */
	struct
	{
		UINT32 clipDataId;
		UINT32 offerId;
		BOOL used;
	} pinned[MAX_PINNED_OFFERS];
	/* The browser holds a picture. Its pixels are fetched when the server
	 * pastes, not when it is copied; `imageAsked` is that fetch. */
	BOOL wantImages;
	BOOL offeredImage;
	BOOL imageAsked;
	/* The files last copied on the remote side; also what they are pinned as. */
	UINT32 remoteListId;
	/* What was asked of the server and not answered yet, in order: the answer
	 * does not say which format it is in. */
	enum
	{
		AWAIT_TEXT,
		AWAIT_FILES,
		AWAIT_IMAGE
	} awaited[MAX_AWAITED];
	UINT32 awaitedCount;
} termixContext;

/* ------------------------------------------------------------------ */
/* wire writer                                                         */
/* ------------------------------------------------------------------ */

static BOOL write_all(int fd, const void* buf, size_t len)
{
	const BYTE* p = (const BYTE*)buf;
	while (len > 0)
	{
		const ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n <= 0)
		{
			if (n < 0 && errno == EINTR)
				continue;
			return FALSE;
		}
		p += n;
		len -= (size_t)n;
	}
	return TRUE;
}

/*
 * The same loop for a file.
 *
 * write_all above sends on a socket, which is not a superset of writing to a
 * file -- send() on a plain descriptor fails with ENOTSOCK. Reusing it to
 * spool a print job wrote nothing, reported nothing, and left ghostscript to
 * be blamed for an empty conversion it never performed.
 */
static BOOL write_file(int fd, const void* buf, size_t len)
{
	const BYTE* p = (const BYTE*)buf;
	while (len > 0)
	{
		const ssize_t n = write(fd, p, len);
		if (n <= 0)
		{
			if (n < 0 && errno == EINTR)
				continue;
			return FALSE;
		}
		p += n;
		len -= (size_t)n;
	}
	return TRUE;
}

/* Frames are emitted from the FreeRDP thread while input arrives on another,
 * so every writer takes the same lock. */
static BOOL wire_send(termixContext* ctx, const char magic[4], const void* payload, UINT32 length)
{
	BYTE header[8];
	memcpy(header, magic, 4);
	header[4] = (BYTE)(length & 0xFF);
	header[5] = (BYTE)((length >> 8) & 0xFF);
	header[6] = (BYTE)((length >> 16) & 0xFF);
	header[7] = (BYTE)((length >> 24) & 0xFF);

	pthread_mutex_lock(&ctx->writeLock);
	BOOL ok = write_all(ctx->sock, header, sizeof(header));
	if (ok && length > 0)
		ok = write_all(ctx->sock, payload, length);
	pthread_mutex_unlock(&ctx->writeLock);
	return ok;
}

/* Same frame, but from two buffers. The encoder owns its output and the header
 * is built here; copying them together only to write them would be a copy of
 * the whole region for nothing. */
static BOOL wire_send_parts(termixContext* ctx, const char magic[4], const void* head,
                            size_t headLen, const void* body, size_t bodyLen)
{
	const UINT32 length = (UINT32)(headLen + bodyLen);
	BYTE header[8];
	memcpy(header, magic, 4);
	header[4] = (BYTE)(length & 0xFF);
	header[5] = (BYTE)((length >> 8) & 0xFF);
	header[6] = (BYTE)((length >> 16) & 0xFF);
	header[7] = (BYTE)((length >> 24) & 0xFF);

	pthread_mutex_lock(&ctx->writeLock);
	BOOL ok = write_all(ctx->sock, header, sizeof(header));
	if (ok)
		ok = write_all(ctx->sock, head, headLen);
	if (ok && bodyLen > 0)
		ok = write_all(ctx->sock, body, bodyLen);
	pthread_mutex_unlock(&ctx->writeLock);
	return ok;
}

static void put_u16(BYTE* p, UINT16 v)
{
	p[0] = (BYTE)(v & 0xFF);
	p[1] = (BYTE)((v >> 8) & 0xFF);
}

static void put_u32(BYTE* p, UINT32 v)
{
	p[0] = (BYTE)(v & 0xFF);
	p[1] = (BYTE)((v >> 8) & 0xFF);
	p[2] = (BYTE)((v >> 16) & 0xFF);
	p[3] = (BYTE)((v >> 24) & 0xFF);
}

static UINT16 read_u16(const BYTE* p)
{
	return (UINT16)(p[0] | (p[1] << 8));
}

static UINT32 read_u32(const BYTE* p)
{
	return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static void wire_error(termixContext* ctx, const char* message)
{
	wire_send(ctx, "ERRR", message, (UINT32)strlen(message));
}

/* ------------------------------------------------------------------ */
/* graphics pipeline callbacks                                         */
/* ------------------------------------------------------------------ */

/*
 * FreeRDP's own pipeline is installed first and then partly overridden.
 *
 * Replacing the whole callback set was tried and does not work: the server
 * drops the session a couple of seconds in, before any surface command, while
 * the same host stays connected when gdi_graphics_pipeline_init owns the
 * channel. The GDI does bookkeeping the channel depends on -- surface
 * registration, cache slots, the reset/resize path -- and reimplementing all of
 * it is neither necessary nor what CLAUDE.md asks for.
 *
 * So the GDI keeps the channel, and DeactivateClientDecoding leaves its
 * SurfaceCommand null, which is exactly the slot the pass-through needs. The
 * frame callbacks are chained rather than replaced: ours emit the wire message,
 * then hand back to the GDI's.
 *
 * gfx->custom belongs to the GDI, so the session is reached through a file
 * static instead. One session per process makes that safe.
 */

static termixContext* g_session = NULL;

static const char* codec_name(UINT16 codecId)
{
	switch (codecId)
	{
		case RDPGFX_CODECID_UNCOMPRESSED:
			return "uncompressed";
		case RDPGFX_CODECID_CAVIDEO:
			return "remotefx";
		case RDPGFX_CODECID_CLEARCODEC:
			return "clearcodec";
		case RDPGFX_CODECID_CAPROGRESSIVE:
			return "progressive";
		case RDPGFX_CODECID_PLANAR:
			return "planar";
		case RDPGFX_CODECID_AVC420:
			return "avc420";
		case RDPGFX_CODECID_ALPHA:
			return "alpha";
		case RDPGFX_CODECID_CAPROGRESSIVE_V2:
			return "progressive-v2";
		case RDPGFX_CODECID_AVC444:
			return "avc444";
		case RDPGFX_CODECID_AVC444v2:
			return "avc444v2";
		default:
			return "unknown";
	}
}

/* Writes the per-codec tally as "avc420=120 clearcodec=8". Silence is the
 * symptom when a server accepts a session and sends nothing, but a session
 * that is busy in the wrong codec looks identical from a frame counter alone. */
static void log_codec_mix(termixContext* ctx)
{
	char line[384];
	size_t used = 0;

	for (UINT16 id = 0; id < ARRAYSIZE(ctx->codecCounts); id++)
	{
		if (ctx->codecCounts[id] == 0 || used >= sizeof(line))
			continue;
		const int n = snprintf(line + used, sizeof(line) - used, "%s%s=%u/%lluKB",
		                       used ? " " : "", codec_name(id), ctx->codecCounts[id],
		                       (unsigned long long)(ctx->codecBytes[id] / 1024u));
		if (n < 0)
			break;
		used += (size_t)n;
	}

	fprintf(stderr, "[%s] codec mix: %s (aux decode-only=%u)\n", TAG,
	        used ? line : "(nothing yet)", ctx->auxDecodeOnly);
	fprintf(stderr, "[%s] input: keys=%u pointer=%u rejected=%u\n", TAG, ctx->keyEvents,
	        ctx->pointerEvents, ctx->inputRejected);
	/* What each path costs. The ratio is the whole argument for compressing
	 * the pixel path, so it is measured rather than assumed. */
	if (ctx->audioBytes)
		fprintf(stderr, "[%s] audio: %lluKB\n", TAG,
		        (unsigned long long)(ctx->audioBytes / 1024u));
	fprintf(stderr,
	        "[%s] regions: %u lossless, %u as pictures; unchanged %lluKB skipped; "
	        "copies %u of %u forwarded; %u flushes unanswered\n",
	        TAG, ctx->rectsSent - ctx->rectsLossy, ctx->rectsLossy,
	        (unsigned long long)(ctx->unchangedBytes / 1024u), ctx->copiesSent,
	        ctx->copiesOffered,
	        ctx->flushSeq - __atomic_load_n(&ctx->flushAcked, __ATOMIC_ACQUIRE));
	fprintf(stderr, "[%s] wire: avc=%lluKB rects=%lluKB (raw %lluKB, %.1fx)\n", TAG,
	        (unsigned long long)(ctx->avcBytes / 1024u),
	        (unsigned long long)(ctx->rectBytesSent / 1024u),
	        (unsigned long long)(ctx->rectBytesRaw / 1024u),
	        ctx->rectBytesSent ? (double)ctx->rectBytesRaw / (double)ctx->rectBytesSent : 0.0);
	fflush(stderr);
}

static pcRdpgfxCapsConfirm gdi_CapsConfirmFn = NULL;

/* Which capset the server picked decides everything downstream: AVC420 is only
 * on the table in 8.1 with AVC420_ENABLED, so a server that confirms 8.0, or
 * 8.1 without the flag, will never send H.264 no matter what the bridge does.
 * Reading it beats inferring it from which codecs happen to show up. */
static UINT tx_CapsConfirm(RdpgfxClientContext* gfx, const RDPGFX_CAPS_CONFIRM_PDU* pdu)
{
	if (pdu && pdu->capsSet)
	{
		const UINT32 version = pdu->capsSet->version;
		const UINT32 flags = pdu->capsSet->flags;
		fprintf(stderr, "[%s] caps confirmed: version=0x%08X flags=0x%08X avc420=%s\n", TAG,
		        version, flags,
		        (flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED)
		            ? "enabled"
		            : ((version >= RDPGFX_CAPVERSION_10 &&
		                !(flags & RDPGFX_CAPS_FLAG_AVC_DISABLED))
		                   ? "implied"
		                   : "no"));
		fflush(stderr);
	}
	return gdi_CapsConfirmFn ? gdi_CapsConfirmFn(gfx, pdu) : CHANNEL_RC_OK;
}

static pcRdpgfxResetGraphics gdi_ResetGraphicsFn = NULL;
static pcRdpgfxCreateSurface gdi_CreateSurfaceFn = NULL;
static pcRdpgfxDeleteSurface gdi_DeleteSurfaceFn = NULL;
static pcRdpgfxMapSurfaceToOutput gdi_MapSurfaceToOutputFn = NULL;
static pcRdpgfxStartFrame gdi_StartFrameFn = NULL;
static pcRdpgfxEndFrame gdi_EndFrameFn = NULL;
static pcRdpgfxSurfaceCommand gdi_SurfaceCommandFn = NULL;
static pcRdpgfxSurfaceToSurface gdi_SurfaceToSurfaceFn = NULL;
static pcRdpgfxUpdateSurfaces gdi_UpdateSurfacesFn = NULL;

/* What the pending region would cost as raw pixels, which is what decides
 * whether it can go straight out or has to wait for the clock. */
static UINT64 pending_bytes(const termixContext* ctx)
{
	UINT64 bytes = 0;
	for (UINT32 i = 0; i < MAX_TRACKED_SURFACES; i++)
	{
		if (!ctx->pending[i].used)
			continue;

		UINT32 nbRects = 0;
		const RECTANGLE_16* rects = region16_rects(&ctx->pending[i].region, &nbRects);
		for (UINT32 r = 0; r < nbRects; r++)
		{
			bytes += (UINT64)(rects[r].right - rects[r].left) *
			         (UINT64)(rects[r].bottom - rects[r].top) * 4u;
		}
	}
	return bytes;
}

static BOOL has_pending_regions(const termixContext* ctx)
{
	for (UINT32 i = 0; i < MAX_TRACKED_SURFACES; i++)
	{
		if (ctx->pending[i].used && !region16_is_empty(&ctx->pending[i].region))
			return TRUE;
	}
	return FALSE;
}

/*
 * Both locks a flush needs, always in this order: the GDI already holds its
 * own when it reports what changed, so taking ours first could leave the
 * channel's thread and the session loop waiting for each other.
 */
static void paint_lock(termixContext* ctx, RdpgfxClientContext* gfx)
{
	if (gfx)
		EnterCriticalSection(&gfx->mux);
	pthread_mutex_lock(&ctx->paintLock);
}

static void paint_unlock(termixContext* ctx, RdpgfxClientContext* gfx)
{
	pthread_mutex_unlock(&ctx->paintLock);
	if (gfx)
		LeaveCriticalSection(&gfx->mux);
}

/*
 * Ends a frame for the browser, which shows what it holds and then answers.
 *
 * Only a frame that carried something is timed. The time runs from here to the
 * answer: the way there, decoding, painting, and the way back.
 */
static void send_frame_end(termixContext* ctx, UINT32 frameId)
{
	if (ctx->unshown)
	{
		pthread_mutex_lock(&ctx->marksLock);
		ctx->marks[ctx->nextMark].id = frameId;
		ctx->marks[ctx->nextMark].sent = GetTickCount64();
		ctx->nextMark = (ctx->nextMark + 1u) % FRAME_MARKS;
		pthread_mutex_unlock(&ctx->marksLock);
	}
	ctx->unshown = FALSE;

	BYTE payload[4];
	put_u32(payload, frameId);
	wire_send(ctx, "FEND", payload, sizeof(payload));
}

static void note_painted(termixContext* ctx, UINT32 frameId)
{
	const UINT64 now = GetTickCount64();
	pthread_mutex_lock(&ctx->marksLock);
	for (UINT32 i = 0; i < FRAME_MARKS; i++)
	{
		if (!ctx->marks[i].sent || ctx->marks[i].id != frameId)
			continue;
		const UINT64 delay = now - ctx->marks[i].sent;
		ctx->marks[i].sent = 0;
		ctx->framesPainted++;
		ctx->paintDelaySum += delay;
		if (delay > ctx->paintDelayMax)
			ctx->paintDelayMax = delay;
		const UINT64 gap = now - ctx->lastPaintTick;
		if (gap < MOVING_GAP_MS && gap > ctx->longestPaintGap)
			ctx->longestPaintGap = gap;
		ctx->lastPaintTick = now;
		break;
	}
	pthread_mutex_unlock(&ctx->marksLock);
}

static UINT64 pending_bytes(const termixContext* ctx);
static BOOL has_pending_regions(const termixContext* ctx);
static void shadow_reset(termixContext* ctx, UINT32 width, UINT32 height);
static void accumulate_invalid_regions(termixContext* ctx, RdpgfxClientContext* gfx);
static void flush_pending_regions(termixContext* ctx, RdpgfxClientContext* gfx, BOOL inFrame);

static UINT tx_ResetGraphics(RdpgfxClientContext* gfx, const RDPGFX_RESET_GRAPHICS_PDU* pdu)
{
	fprintf(stderr, "[%s] reset graphics %ux%u\n", TAG, pdu->width, pdu->height);
	fflush(stderr);

	/* No HELO from here: gdi_ResetGraphics calls update->DesktopResize, and
	 * tx_desktop_resize sends it. Sending one here as well would resize the
	 * browser canvas twice, and assigning a canvas size clears it. */
	return gdi_ResetGraphicsFn ? gdi_ResetGraphicsFn(gfx, pdu) : CHANNEL_RC_OK;
}

static UINT tx_CreateSurface(RdpgfxClientContext* gfx, const RDPGFX_CREATE_SURFACE_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		BYTE payload[7];
		put_u16(payload, pdu->surfaceId);
		put_u16(payload + 2, pdu->width);
		put_u16(payload + 4, pdu->height);
		payload[6] = (BYTE)pdu->pixelFormat;
		wire_send(ctx, "SURF", payload, sizeof(payload));
	}
	return gdi_CreateSurfaceFn ? gdi_CreateSurfaceFn(gfx, pdu) : CHANNEL_RC_OK;
}

static UINT tx_DeleteSurface(RdpgfxClientContext* gfx, const RDPGFX_DELETE_SURFACE_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		BYTE payload[2];
		put_u16(payload, pdu->surfaceId);
		/* Its slot too: every change of size brings a new surface, and a slot
		 * kept for each would run out and leave the desktop frozen. */
		paint_lock(ctx, gfx);
		for (UINT32 i = 0; i < MAX_TRACKED_SURFACES; i++)
		{
			if (!ctx->pending[i].used || ctx->pending[i].id != pdu->surfaceId)
				continue;
			region16_uninit(&ctx->pending[i].region);
			ctx->pending[i].used = FALSE;
		}
		wire_send(ctx, "DELS", payload, sizeof(payload));
		paint_unlock(ctx, gfx);
	}
	return gdi_DeleteSurfaceFn ? gdi_DeleteSurfaceFn(gfx, pdu) : CHANNEL_RC_OK;
}

static UINT tx_MapSurfaceToOutput(RdpgfxClientContext* gfx,
                                  const RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		BYTE payload[10];
		put_u16(payload, pdu->surfaceId);
		put_u32(payload + 2, pdu->outputOriginX);
		put_u32(payload + 6, pdu->outputOriginY);
		wire_send(ctx, "SMAP", payload, sizeof(payload));
	}
	return gdi_MapSurfaceToOutputFn ? gdi_MapSurfaceToOutputFn(gfx, pdu) : CHANNEL_RC_OK;
}

static UINT tx_StartFrame(RdpgfxClientContext* gfx, const RDPGFX_START_FRAME_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		BYTE payload[4];
		put_u32(payload, pdu->frameId);
		wire_send(ctx, "FBEG", payload, sizeof(payload));
	}
	return gdi_StartFrameFn ? gdi_StartFrameFn(gfx, pdu) : CHANNEL_RC_OK;
}

static UINT tx_EndFrame(RdpgfxClientContext* gfx, const RDPGFX_END_FRAME_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		/* Before the GDI, which clears the invalid region as it paints. */
		paint_lock(ctx, gfx);
		accumulate_invalid_regions(ctx, gfx);
		if (has_pending_regions(ctx))
		{
			/* How often the server changes the screen, and the longest it kept
			 * the viewer waiting while something was moving. This is the rate
			 * nothing on this side can raise. */
			const UINT64 now = GetTickCount64();
			const UINT64 gap = now - ctx->lastUpdateTick;
			if (gap < MOVING_GAP_MS && gap > ctx->longestGap)
				ctx->longestGap = gap;
			ctx->lastUpdateTick = now;
			ctx->updatesSeen++;
		}
		flush_pending_regions(ctx, gfx, TRUE);
		/* A copy whose uncovered strips have to wait for the clock waits with
		 * them. Ended here, the window would be shown moved with its old edge
		 * still behind it; the flush that sends the strips ends the frame. */
		if (!ctx->unshown || !has_pending_regions(ctx))
			send_frame_end(ctx, pdu->frameId);
		paint_unlock(ctx, gfx);
	}
	return gdi_EndFrameFn ? gdi_EndFrameFn(gfx, pdu) : CHANNEL_RC_OK;
}

/*
 * Emits one AVC420 bitstream, untouched, with the rects that place it.
 *
 * The metablock is freed the moment the surface command returns, so the rects
 * are copied into the payload here rather than referenced.
 *
 * magic is "AVCF" for a picture to paint and "AVCX" for AVC444's auxiliary
 * view, which the browser decodes and throws away (see tx_SurfaceCommand).
 */
static UINT send_avc_frame(termixContext* ctx, const RDPGFX_SURFACE_COMMAND* cmd,
                           const RDPGFX_AVC420_BITMAP_STREAM* avc, const char* magic)
{
	if (!avc || !avc->data || avc->length == 0)
		return CHANNEL_RC_OK;

	const UINT32 numRects = avc->meta.numRegionRects;
	const size_t headerLen = 2 + 8 + 2;
	const size_t rectsLen = (size_t)numRects * 8u;
	const size_t total = headerLen + rectsLen + avc->length;

	if (total > MAX_FRAME_PAYLOAD)
	{
		wire_error(ctx, "frame exceeds maximum payload");
		return CHANNEL_RC_OK;
	}

	BYTE* payload = (BYTE*)malloc(total);
	if (!payload)
		return CHANNEL_RC_NO_MEMORY;

	BYTE* p = payload;
	put_u16(p, (UINT16)cmd->surfaceId);
	p += 2;
	put_u16(p, (UINT16)cmd->left);
	p += 2;
	put_u16(p, (UINT16)cmd->top);
	p += 2;
	put_u16(p, (UINT16)cmd->right);
	p += 2;
	put_u16(p, (UINT16)cmd->bottom);
	p += 2;
	put_u16(p, (UINT16)numRects);
	p += 2;

	for (UINT32 i = 0; i < numRects; i++)
	{
		const RECTANGLE_16* r = &avc->meta.regionRects[i];
		put_u16(p, r->left);
		p += 2;
		put_u16(p, r->top);
		p += 2;
		put_u16(p, r->right);
		p += 2;
		put_u16(p, r->bottom);
		p += 2;
	}

	memcpy(p, avc->data, avc->length);

	/* BRIDGE_DUMP_AVC writes the forwarded bitstream to a file, so a stream a
	 * browser refuses can be handed to a decoder that explains itself. Off
	 * unless the path is set: a session's worth of H.264 is not something to
	 * write to disk by accident. */
	{
		static FILE* dump = NULL;
		static BOOL dumpTried = FALSE;
		if (!dumpTried)
		{
			dumpTried = TRUE;
			const char* path = getenv("BRIDGE_DUMP_AVC");
			if (path && *path)
			{
				dump = fopen(path, "wb");
				fprintf(stderr, "[%s] dumping avc to %s (%s)\n", TAG, path,
				        dump ? "open" : "failed");
				fflush(stderr);
			}
		}
		if (dump)
		{
			fwrite(avc->data, 1, avc->length, dump);
			fflush(dump);
		}
	}

	ctx->avcSeen = TRUE;

	/* Only pictures count as frames: the fps line is what the viewer sees. */
	if (magic[3] == 'F')
		ctx->frameCount++;
	ctx->avcBytes += total;
	wire_send(ctx, magic, payload, (UINT32)total);
	free(payload);
	return CHANNEL_RC_OK;
}

/*
 * Sends a decoded region as raw BGRA.
 *
 * The GDI keeps each surface as a flat buffer, so the changed rectangle is
 * copied out row by row -- the rows are not contiguous, the surface stride is.
 *
 * Raw rather than re-encoded on purpose: compressing here would be guacd's
 * design, and guacd's cost. This path only runs for hosts that never send
 * H.264, and the notice in the UI says so.
 */
/*
 * Whether a region is a picture rather than a user interface.
 *
 * The measurement that chose WebP also said lossy q=90 is four times smaller
 * again than lossless. The reason not to take it is text: lossy encoding of
 * antialiased glyphs is exactly what makes a remote desktop look like one.
 *
 * But most of a desktop is not text, and the bytes are not in the text. A
 * wallpaper, a photograph, a video frame the server chose not to encode --
 * these are where the megabytes go, and they are also where lossy costs
 * nothing anyone can see. So the two are told apart and each gets what suits
 * it.
 *
 * The signal is how many distinct colours a sample holds. A window, a menu, a
 * page of text: a few flat fills plus the shades its edges are smoothed with,
 * so a small fraction of the pixels are distinct. A photograph: very nearly
 * all of them.
 *
 * The threshold is deliberately far to the safe side. Calling a picture an
 * interface only costs bytes; calling text a picture costs the thing this
 * whole path exists to deliver.
 */
#define PHOTO_MIN_PIXELS 16384u
#define PHOTO_SAMPLES 1024u
#define PHOTO_TABLE 4096u /* a power of two, four times the sample */
#define PHOTO_DISTINCT_PERCENT 60u
/* High enough that the difference is not visible on a photograph, which is the
 * only thing it is ever applied to. */
#define PICTURE_QUALITY 90u

static BOOL region_is_picture(const BYTE* rgba, size_t stride, UINT32 width, UINT32 height)
{
	const UINT32 pixels = width * height;

	/* Small regions are the interface almost by definition -- a caret, a
	 * button, a line of text -- and too cheap for the choice to matter. */
	if (pixels < PHOTO_MIN_PIXELS)
		return FALSE;

	UINT32 table[PHOTO_TABLE];
	memset(table, 0, sizeof(table));

	/* Spread the sample. A picture often sits inside a flat border, and a
	 * corner would describe the border rather than the picture. */
	const UINT32 step = pixels / PHOTO_SAMPLES ? pixels / PHOTO_SAMPLES : 1;
	UINT32 distinct = 0;
	UINT32 sampled = 0;
	for (UINT32 i = 0; i < pixels; i += step)
	{
		const size_t at = (size_t)(i / width) * stride + (size_t)(i % width) * 4u;
		const UINT32 key =
		    ((UINT32)rgba[at] << 16) | ((UINT32)rgba[at + 1] << 8) | (UINT32)rgba[at + 2];

		/* Open addressing, with the key stored one above itself so that zero
		 * can mean empty without excluding black. */
		UINT32 slot = (key * 2654435761u) & (PHOTO_TABLE - 1u);
		while (table[slot] && table[slot] != key + 1u)
			slot = (slot + 1u) & (PHOTO_TABLE - 1u);
		if (!table[slot])
		{
			table[slot] = key + 1u;
			distinct++;
		}
		sampled++;
	}

	return sampled > 0 && distinct * 100u > sampled * PHOTO_DISTINCT_PERCENT;
}

/*
 * Remote audio, on its way to the browser.
 *
 * Called from FreeRDP's rdpsnd device -- see rdpsnd_termix.c, which is
 * dlopened into this process precisely so that these samples arrive here
 * instead of at a sound card this container does not have.
 *
 * Each chunk carries its own format. It costs eight bytes against a payload
 * measured in kilobytes, and it buys two things: a browser that can configure
 * itself without a separate announcement to miss, and a recording that still
 * knows how to play its audio years later.
 */
/*
 * A print job, on its way to becoming a file the viewer can open.
 *
 * Called from FreeRDP's printer driver -- see printer_termix.c. What arrives
 * is PostScript, because the printer is announced to Windows under the name of
 * a PostScript driver, and nothing in a browser can open PostScript. So the
 * job is collected and handed to ghostscript when it closes.
 *
 * Collected rather than streamed because that is what the conversion needs: a
 * PDF is written back to front, with its cross-reference table at the end, so
 * there is nothing to send until the whole job has been converted.
 */
static void print_job_reset(termixContext* ctx)
{
	free(ctx->printJob);
	ctx->printJob = NULL;
	ctx->printJobSize = 0;
	ctx->printJobCapacity = 0;
	ctx->printJobId = 0;
}

void termix_print_write(unsigned job, const void* data, size_t size)
{
	termixContext* ctx = g_session;
	if (!ctx || !data || size == 0)
		return;

	/* A new id means the previous job never closed. Keeping its bytes would
	 * splice two documents into one. */
	if (ctx->printJob && ctx->printJobId != job)
		print_job_reset(ctx);
	ctx->printJobId = job;

	if (ctx->printJobSize + size > MAX_PRINT_JOB_BYTES)
	{
		if (ctx->printJobSize <= MAX_PRINT_JOB_BYTES)
		{
			fprintf(stderr, "[%s] print job %u exceeds %u MB; dropping it\n", TAG, job,
			        MAX_PRINT_JOB_BYTES / (1024u * 1024u));
			fflush(stderr);
		}
		/* Marked past the limit so the rest of the job is discarded in silence
		 * rather than warning once per chunk. */
		ctx->printJobSize = MAX_PRINT_JOB_BYTES + 1;
		return;
	}

	if (ctx->printJobSize + size > ctx->printJobCapacity)
	{
		size_t capacity = ctx->printJobCapacity ? ctx->printJobCapacity * 2 : 256u * 1024u;
		while (capacity < ctx->printJobSize + size)
			capacity *= 2;
		BYTE* grown = (BYTE*)realloc(ctx->printJob, capacity);
		if (!grown)
		{
			print_job_reset(ctx);
			return;
		}
		ctx->printJob = grown;
		ctx->printJobCapacity = capacity;
	}

	memcpy(ctx->printJob + ctx->printJobSize, data, size);
	ctx->printJobSize += size;
}

/*
 * Converts the collected job and sends it.
 *
 * ghostscript is spawned rather than linked: it is a large program with a
 * licence of its own, and a crash in it should cost a print job rather than
 * the session. Temporary files rather than pipes because pdfwrite seeks
 * around its output as it builds the cross-reference table, which a pipe
 * cannot do.
 */
static BYTE* convert_to_pdf(const BYTE* postscript, size_t size, size_t* pdfSize)
{
	char inPath[] = "/tmp/termix-print-XXXXXX";
	char outPath[] = "/tmp/termix-print-XXXXXX";
	BYTE* pdf = NULL;
	*pdfSize = 0;

	const int inFd = mkstemp(inPath);
	if (inFd < 0)
	{
		fprintf(stderr, "[%s] could not open a spool file: %s\n", TAG, strerror(errno));
		fflush(stderr);
		return NULL;
	}
	const int outFd = mkstemp(outPath);
	if (outFd < 0)
	{
		close(inFd);
		unlink(inPath);
		return NULL;
	}
	close(outFd);

	if (!write_file(inFd, postscript, size))
	{
		fprintf(stderr, "[%s] could not spool the print job: %s\n", TAG, strerror(errno));
		fflush(stderr);
		close(inFd);
		goto done;
	}
	close(inFd);

	{
		/*
		 * Waiting for this child needs SIGCHLD back for the duration.
		 *
		 * The accept loop ignores it so that finished sessions are reaped without
		 * anyone asking, and under SIG_IGN waitpid cannot report a status -- it
		 * waits, then fails with ECHILD. Ghostscript converted the job perfectly
		 * and was pronounced a failure on the strength of that.
		 */
		void (*previous)(int) = signal(SIGCHLD, SIG_DFL);
		const pid_t pid = fork();
		if (pid < 0)
		{
			fprintf(stderr, "[%s] could not start ghostscript: %s\n", TAG, strerror(errno));
			fflush(stderr);
			(void)signal(SIGCHLD, previous);
			goto done;
		}

		if (pid == 0)
		{
			/* Ghostscript is chatty on stdout and this process's stdout is the
			 * wire. Everything it has to say goes to stderr with the rest of the
			 * logging. */
			(void)dup2(STDERR_FILENO, STDOUT_FILENO);

			/* One argument, not two. Ghostscript reads -sOutputFile=<path> as a
			 * single token; split, it never learns where to write, exits cleanly
			 * and produces nothing. */
			char outArg[sizeof(outPath) + 16];
			(void)snprintf(outArg, sizeof(outArg), "-sOutputFile=%s", outPath);
			execlp("gs", "gs", "-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-sDEVICE=pdfwrite", outArg,
			       inPath, (char*)NULL);
			_exit(127);
		}

		int status = 0;
		const pid_t waited = waitpid(pid, &status, 0);
		(void)signal(SIGCHLD, previous);

		/* ECHILD means something else reaped it, which is not the same as
		 * failing. The converted file is the real answer either way, so the only
		 * status worth refusing on is one we actually saw. */
		if (waited == pid && (!WIFEXITED(status) || WEXITSTATUS(status) != 0))
		{
			fprintf(stderr, "[%s] ghostscript could not convert the print job (status %d)\n", TAG,
			        status);
			fflush(stderr);
			goto done;
		}
	}

	{
		FILE* out = fopen(outPath, "rb");
		if (!out)
		{
			fprintf(stderr, "[%s] could not read the converted job: %s\n", TAG, strerror(errno));
			fflush(stderr);
			goto done;
		}

		fseek(out, 0, SEEK_END);
		const long length = ftell(out);
		fseek(out, 0, SEEK_SET);
		if (length <= 0)
		{
			fprintf(stderr, "[%s] ghostscript exited cleanly and wrote nothing\n", TAG);
			fflush(stderr);
		}
		if (length > 0 && (size_t)length <= MAX_PRINT_JOB_BYTES)
		{
			pdf = (BYTE*)malloc((size_t)length);
			if (pdf && fread(pdf, 1, (size_t)length, out) == (size_t)length)
				*pdfSize = (size_t)length;
			else
			{
				free(pdf);
				pdf = NULL;
			}
		}
		fclose(out);
	}

done:
	unlink(inPath);
	unlink(outPath);
	return pdf;
}

void termix_print_close(unsigned job)
{
	termixContext* ctx = g_session;
	if (!ctx)
		return;

	if (!ctx->printJob || ctx->printJobSize == 0 || ctx->printJobSize > MAX_PRINT_JOB_BYTES)
	{
		print_job_reset(ctx);
		return;
	}

	size_t pdfSize = 0;
	BYTE* pdf = convert_to_pdf(ctx->printJob, ctx->printJobSize, &pdfSize);
	fprintf(stderr, "[%s] print job %u: %zu bytes of postscript -> %zu bytes of pdf\n", TAG, job,
	        ctx->printJobSize, pdfSize);
	fflush(stderr);
	print_job_reset(ctx);

	if (!pdf || pdfSize == 0)
		return;

	/*
	 * In pieces, with the id in front of each, so the browser can reassemble a
	 * document larger than a wire frame. Flag 0 opens, 1 carries, 2 closes.
	 */
	BYTE header[8];
	put_u32(header, (UINT32)job);

	char name[64];
	const int nameLength =
	    snprintf(name, sizeof(name), "print-%u.pdf", ++ctx->printJobsSent);
	put_u32(header + 4, 0);
	wire_send_parts(ctx, "PRNJ", header, sizeof(header), name, (size_t)nameLength);

	for (size_t at = 0; at < pdfSize; at += PRINT_CHUNK_BYTES)
	{
		const size_t piece = pdfSize - at < PRINT_CHUNK_BYTES ? pdfSize - at : PRINT_CHUNK_BYTES;
		put_u32(header + 4, 1);
		wire_send_parts(ctx, "PRNJ", header, sizeof(header), pdf + at, piece);
	}

	put_u32(header + 4, 2);
	wire_send_parts(ctx, "PRNJ", header, sizeof(header), NULL, 0);
	free(pdf);
}

void termix_audio_sink(const void* pcm, size_t bytes, unsigned rate, unsigned channels,
                       unsigned bits)
{
	termixContext* ctx = g_session;
	if (!ctx || !pcm || bytes == 0 || bytes > MAX_FRAME_PAYLOAD - 8)
		return;

	/* A format the browser cannot make sense of is worse than silence: it would
	 * play noise at the wrong rate. The device only ever accepts 16 bit PCM, so
	 * this is a guard against a path that should not exist rather than a case
	 * that is expected. */
	if (bits != 16 || rate == 0 || channels == 0 || channels > 2)
	{
		static BOOL warned = FALSE;
		if (!warned)
		{
			warned = TRUE;
			fprintf(stderr, "[%s] dropping audio in an unexpected format: %u Hz %u ch %u bit\n", TAG,
			        rate, channels, bits);
			fflush(stderr);
		}
		return;
	}

	BYTE header[8];
	put_u32(header, (UINT32)rate);
	put_u16(header + 4, (UINT16)channels);
	put_u16(header + 6, (UINT16)bits);

	if (ctx->audioBytes == 0)
	{
		fprintf(stderr, "[%s] first audio: %u Hz, %u channels, %u bit\n", TAG, rate, channels, bits);
		fflush(stderr);
	}
	ctx->audioBytes += bytes;
	wire_send_parts(ctx, "SNDA", header, sizeof(header), pcm, bytes);
}

/*
 * Sends one region of a picture this side holds as RGBA.
 *
 * RGBA because that is what an ImageData holds: any other order would make the
 * browser swap channels for every pixel in a JavaScript loop, in the worker
 * that also has to paint it.
 */
static UINT send_pixels(termixContext* ctx, UINT16 surfaceId, UINT32 left, UINT32 top,
                        UINT32 width, UINT32 height, const BYTE* pixels, size_t stride)
{
	const size_t bytes = (size_t)width * height * 4u;
	const size_t total = 10 + bytes;
	if (total > MAX_FRAME_PAYLOAD)
		return CHANNEL_RC_OK;

	BYTE header[10];
	put_u16(header, surfaceId);
	put_u16(header + 2, (UINT16)left);
	put_u16(header + 4, (UINT16)top);
	put_u16(header + 6, (UINT16)width);
	put_u16(header + 8, (UINT16)height);

	ctx->unshown = TRUE;
	ctx->rectsSent++;
	ctx->rectBytesRaw += total;

	/* BRIDGE_DUMP_RECT writes the raw regions to a file, each behind its own
	 * u16 width and height, so a compression strategy can be tried against
	 * what a session actually sends rather than against a guess about it. Off
	 * unless the path is set: this is the path that moves hundreds of
	 * megabytes, and it would fill a disk. */
	{
		static FILE* dump = NULL;
		static BOOL dumpTried = FALSE;
		if (!dumpTried)
		{
			dumpTried = TRUE;
			const char* path = getenv("BRIDGE_DUMP_RECT");
			if (path && *path)
			{
				dump = fopen(path, "wb");
				fprintf(stderr, "[%s] dumping regions to %s (%s)\n", TAG, path,
				        dump ? "open" : "failed");
				fflush(stderr);
			}
		}
		if (dump)
		{
			BYTE geometry[4];
			put_u16(geometry, (UINT16)width);
			put_u16(geometry + 2, (UINT16)height);
			fwrite(geometry, 1, sizeof(geometry), dump);
			for (UINT32 y = 0; y < height; y++)
				fwrite(pixels + y * stride, 4u, width, dump);
		}
	}

	/*
	 * WebP, because the browser can decode it and this process cannot afford
	 * to do anything clever.
	 *
	 * Screen pixels are the most redundant thing on this wire -- flat window
	 * chrome, repeated text antialiasing, a background that is one colour for
	 * thousands of pixels -- and this path was sending four uncompressed bytes
	 * of them per pixel. Measured over a real minute of a real session, 993 MB
	 * of regions:
	 *
	 *   deflate level 1      2.5x   0.75 ms/region
	 *   deflate level 6      2.7x   2.06
	 *   PNG                  3.2x   4.32
	 *   WebP lossless m=0    4.3x   0.63
	 *
	 * WebP lossless is not a trade. It compresses better than any of them and
	 * costs less than the deflate it replaces, because its predictors are
	 * built for pictures while deflate is looking for repeated byte strings in
	 * something that is not text.
	 *
	 * Lossless matters more than the ratio here. The same measurement puts
	 * lossy q=75 at 23.7x, which is tempting until you remember that most of
	 * this path is text: lossy encoding of antialiased glyphs is exactly what
	 * makes a remote desktop look like a remote desktop. It stays available
	 * behind BRIDGE_RECT_QUALITY for links where that trade is worth making.
	 *
	 * Anything WebP refuses goes raw, under the magic that says so.
	 */
	const BYTE* encoded = NULL;
	size_t encodedSize = 0;
	WebPConfig config;
	WebPPicture picture;
	WebPMemoryWriter writer;
	WebPMemoryWriterInit(&writer);

	if (WebPConfigInit(&config) && WebPPictureInit(&picture))
	{
		const BOOL asPicture =
		    !ctx->losslessOnly && region_is_picture(pixels, stride, width, height);

		if (ctx->rectQuality > 0 || asPicture)
		{
			config.lossless = 0;
			config.quality =
			    (float)(ctx->rectQuality > 0 ? ctx->rectQuality : PICTURE_QUALITY);
			config.method = 0;
			ctx->rectsLossy++;
		}
		else
			WebPConfigLosslessPreset(&config, 0);

		/* One thread. This process already has a desktop to decode, and the
		 * encode is fast enough that a second thread would cost more in
		 * scheduling than it saves. */
		config.thread_level = 0;

		picture.use_argb = 1;
		picture.width = (int)width;
		picture.height = (int)height;
		picture.writer = WebPMemoryWrite;
		picture.custom_ptr = &writer;

		if (WebPPictureImportRGBA(&picture, pixels, (int)stride) &&
		    WebPEncode(&config, &picture))
		{
			encoded = writer.mem;
			encodedSize = writer.size;
		}
		WebPPictureFree(&picture);
	}

	if (encoded && encodedSize > 0 && encodedSize + 10 < total)
	{
		ctx->rectBytesSent += 10 + encodedSize;
		wire_send_parts(ctx, "RECW", header, sizeof(header), encoded, encodedSize);
	}
	else
	{
		BYTE* packed = (BYTE*)malloc(bytes);
		if (packed)
		{
			for (UINT32 y = 0; y < height; y++)
				memcpy(packed + (size_t)y * width * 4u, pixels + y * stride, (size_t)width * 4u);
			ctx->rectBytesSent += total;
			wire_send_parts(ctx, "RECT", header, sizeof(header), packed, bytes);
			free(packed);
		}
	}

	WebPMemoryWriterClear(&writer);
	return CHANNEL_RC_OK;
}

/* Whether the shadow describes the canvas. It does until the browser paints
 * video of its own, and again once it has said it cannot. */
static BOOL diffing(const termixContext* ctx)
{
	return ctx->shadow && (!ctx->avcSeen || ctx->serverDecode);
}

/* Starts over from a cleared canvas. The caller holds paintLock. */
static void shadow_reset(termixContext* ctx, UINT32 width, UINT32 height)
{
	if (!ctx->shadow || width != ctx->shadowWidth || height != ctx->shadowHeight)
	{
		free(ctx->shadow);
		ctx->shadow = (BYTE*)calloc((size_t)width * height, 4u);
		ctx->shadowWidth = ctx->shadow ? width : 0;
		ctx->shadowHeight = ctx->shadow ? height : 0;
		return;
	}
	memset(ctx->shadow, 0, (size_t)width * height * 4u);
}

/* Takes a rect of the scratch into the shadow and sends it from there. */
static void commit_rect(termixContext* ctx, UINT16 surfaceId, UINT32 originX, UINT32 originY,
                        size_t scratchStride, UINT32 x, UINT32 y, UINT32 width, UINT32 height)
{
	const size_t stride = (size_t)ctx->shadowWidth * 4u;
	BYTE* target = ctx->shadow + (size_t)(originY + y) * stride + (size_t)(originX + x) * 4u;
	for (UINT32 row = 0; row < height; row++)
		memcpy(target + row * stride,
		       ctx->scratch + (size_t)(y + row) * scratchStride + (size_t)x * 4u,
		       (size_t)width * 4u);
	send_pixels(ctx, surfaceId, originX + x, originY + y, width, height, target, stride);
}

/*
 * Sends the parts of a dirty region that differ from what the browser shows.
 *
 * Compared in tiles, and runs of changed tiles are joined: first along a row,
 * then with the row above when it changed in exactly the same places. One
 * larger picture both compresses better and costs less to decode than many
 * small ones.
 */
static void send_changed(termixContext* ctx, UINT16 surfaceId, UINT32 left, UINT32 top,
                         UINT32 width, UINT32 height)
{
	const size_t scratchStride = (size_t)width * 4u;
	const size_t shadowStride = (size_t)ctx->shadowWidth * 4u;
	const UINT32 columns = (width + DIFF_TILE - 1u) / DIFF_TILE;

	BYTE* changed = (BYTE*)calloc(columns, 2u);
	if (!changed)
	{
		commit_rect(ctx, surfaceId, left, top, scratchStride, 0, 0, width, height);
		return;
	}
	BYTE* open = changed + columns; /* the row pattern of the band being grown */
	UINT32 bandTop = 0;
	BOOL bandOpen = FALSE;

	for (UINT32 y = 0;; y += DIFF_TILE)
	{
		const BOOL end = y >= height;
		BOOL any = FALSE;
		memset(changed, 0, columns);
		if (!end)
		{
			const UINT32 rows = height - y < DIFF_TILE ? height - y : DIFF_TILE;
			for (UINT32 c = 0; c < columns; c++)
			{
				const UINT32 x = c * DIFF_TILE;
				const size_t span = (size_t)(width - x < DIFF_TILE ? width - x : DIFF_TILE) * 4u;
				for (UINT32 row = y; row < y + rows; row++)
				{
					if (memcmp(ctx->scratch + row * scratchStride + (size_t)x * 4u,
					           ctx->shadow + (size_t)(top + row) * shadowStride +
					               (size_t)(left + x) * 4u,
					           span) != 0)
					{
						changed[c] = 1;
						any = TRUE;
						break;
					}
				}
				if (!changed[c])
					ctx->unchangedBytes += span * rows;
			}
		}

		if (bandOpen && (end || !any || memcmp(changed, open, columns) != 0))
		{
			const UINT32 bandHeight = (y < height ? y : height) - bandTop;
			for (UINT32 c = 0; c < columns; c++)
			{
				if (!open[c])
					continue;
				UINT32 last = c;
				while (last + 1u < columns && open[last + 1u])
					last++;
				const UINT32 x = c * DIFF_TILE;
				const UINT32 right = (last + 1u) * DIFF_TILE < width ? (last + 1u) * DIFF_TILE : width;
				commit_rect(ctx, surfaceId, left, top, scratchStride, x, bandTop, right - x,
				            bandHeight);
				c = last;
			}
			bandOpen = FALSE;
		}
		if (end)
			break;
		if (any && !bandOpen)
		{
			memcpy(open, changed, columns);
			bandTop = y;
			bandOpen = TRUE;
		}
	}
	free(changed);
}

/*
 * What nearly every surface holds, turned into what a browser wants.
 *
 * The library's converter works for every pair of formats and pays for that
 * per pixel: comparing a full screen that had not changed took 20 ms, nearly
 * all of it there. This is one word per pixel, which the compiler vectorises
 * when it is allowed to.
 */
__attribute__((optimize("O3"))) static void bgrx_row_to_rgba(BYTE* restrict to,
                                                             const BYTE* restrict from,
                                                             UINT32 width)
{
	for (UINT32 x = 0; x < width; x++)
	{
		UINT32 v;
		memcpy(&v, from + (size_t)x * 4u, 4);
		v = 0xFF000000u | ((v & 0xFFu) << 16) | (v & 0xFF00u) | ((v >> 16) & 0xFFu);
		memcpy(to + (size_t)x * 4u, &v, 4);
	}
}

/* The caller holds both locks: the session loop flushes too, and a surface may
 * be deleted by the channel's thread meanwhile. */
static UINT send_surface_rect(termixContext* ctx, RdpgfxClientContext* gfx, UINT16 surfaceId,
                              UINT32 rectLeft, UINT32 rectTop, UINT32 rectRight,
                              UINT32 rectBottom)
{
	if (!gfx->GetSurfaceData)
		return CHANNEL_RC_OK;

	const gdiGfxSurface* surface =
	    (const gdiGfxSurface*)gfx->GetSurfaceData(gfx, surfaceId);
	if (!surface || !surface->data)
		return CHANNEL_RC_OK;

	/* Clamp to the surface: a command may name a region larger than what was
	 * actually allocated, and reading past the buffer would be a crash. */
	UINT32 maxRight = surface->width;
	UINT32 maxBottom = surface->height;
	const BOOL diff = diffing(ctx);
	if (diff)
	{
		/* Surfaces are padded past the desktop, and so past the canvas. */
		if (maxRight > ctx->shadowWidth)
			maxRight = ctx->shadowWidth;
		if (maxBottom > ctx->shadowHeight)
			maxBottom = ctx->shadowHeight;
	}
	const UINT32 left = rectLeft < maxRight ? rectLeft : maxRight;
	const UINT32 top = rectTop < maxBottom ? rectTop : maxBottom;
	const UINT32 right = rectRight < maxRight ? rectRight : maxRight;
	const UINT32 bottom = rectBottom < maxBottom ? rectBottom : maxBottom;
	if (right <= left || bottom <= top)
		return CHANNEL_RC_OK;

	const UINT32 width = right - left;
	const UINT32 height = bottom - top;
	const size_t bytes = (size_t)width * height * 4u;
	if (bytes > ctx->scratchSize)
	{
		BYTE* grown = (BYTE*)realloc(ctx->scratch, bytes);
		if (!grown)
			return CHANNEL_RC_NO_MEMORY;
		ctx->scratch = grown;
		ctx->scratchSize = bytes;
	}

	/* A desktop is opaque either way. An alpha the server left at zero would
	 * make the encoder drop the colour under it. */
	if (surface->format == PIXEL_FORMAT_BGRX32 || surface->format == PIXEL_FORMAT_BGRA32)
	{
		for (UINT32 row = 0; row < height; row++)
			bgrx_row_to_rgba(ctx->scratch + (size_t)row * width * 4u,
			                 surface->data + (size_t)(top + row) * surface->scanline +
			                     (size_t)left * 4u,
			                 width);
	}
	else
	{
		if (!freerdp_image_copy_no_overlap(ctx->scratch, PIXEL_FORMAT_RGBA32, width * 4u, 0, 0,
		                                   width, height, surface->data, surface->format,
		                                   surface->scanline, left, top, NULL, FREERDP_FLIP_NONE))
			return CHANNEL_RC_OK;
		for (size_t at = 3; at < bytes; at += 4)
			ctx->scratch[at] = 0xFF;
	}

	if (diff)
		send_changed(ctx, surfaceId, left, top, width, height);
	else
		send_pixels(ctx, surfaceId, left, top, width, height, ctx->scratch, (size_t)width * 4u);
	return CHANNEL_RC_OK;
}

/* More often is smoother and costs more: every state sent is one that was not
 * merged into the next. BRIDGE_FLUSH_MS is for a link that is short of
 * bandwidth rather than of time. */
static UINT32 flush_interval(const termixContext* ctx)
{
	return ctx->flushMs ? ctx->flushMs : FALLBACK_FLUSH_MS;
}

/* Large flushes the browser has not answered yet, for as long as that means
 * anything. */
static BOOL browser_is_behind(const termixContext* ctx, UINT64 now)
{
	const UINT32 acked = __atomic_load_n(&ctx->flushAcked, __ATOMIC_ACQUIRE);
	return ctx->flushSeq - acked >= MAX_FLUSHES_IN_FLIGHT &&
	       now - ctx->lastFlushTick < FLUSH_ACK_TIMEOUT_MS;
}

/*
 * A scroll or a window being dragged: the server says "these pixels moved".
 *
 * The GDI carries it out on its own surface and marks the destination dirty,
 * which alone would send all of it again as a picture. Forwarded, the browser
 * moves its own pixels and the same move is applied to the shadow, so the
 * flush that follows finds the destination already right and sends only what
 * was uncovered.
 *
 * Nothing depends on the browser's pixels being current: whatever the canvas
 * holds, the shadow holds too, and a difference is found and sent.
 */
static void forward_copy(termixContext* ctx, const RDPGFX_SURFACE_TO_SURFACE_PDU* pdu)
{
	if (!diffing(ctx) || !ctx->copyRects || pdu->surfaceIdSrc != pdu->surfaceIdDest)
		return;

	const UINT32 srcX = pdu->rectSrc.left;
	const UINT32 srcY = pdu->rectSrc.top;
	if (pdu->rectSrc.right <= srcX || pdu->rectSrc.bottom <= srcY)
		return;

	for (UINT16 i = 0; i < pdu->destPtsCount; i++)
	{
		const UINT32 dstX = pdu->destPts[i].x;
		const UINT32 dstY = pdu->destPts[i].y;
		const UINT32 farX = srcX > dstX ? srcX : dstX;
		const UINT32 farY = srcY > dstY ? srcY : dstY;
		if (farX >= ctx->shadowWidth || farY >= ctx->shadowHeight)
			continue;
		UINT32 width = pdu->rectSrc.right - srcX;
		UINT32 height = pdu->rectSrc.bottom - srcY;
		if (width > ctx->shadowWidth - farX)
			width = ctx->shadowWidth - farX;
		if (height > ctx->shadowHeight - farY)
			height = ctx->shadowHeight - farY;
		if (width * height < MIN_COPY_PIXELS)
			continue;

		/* Also, and above all, when the browser is behind. Twelve bytes are
		 * never what holds a link up, and without them the whole window goes
		 * out as a picture: on a 10 Mbit link one late answer then made every
		 * later step ten times larger, and the session never caught up. */
		ctx->copiesOffered++;
		const size_t stride = (size_t)ctx->shadowWidth * 4u;
		for (UINT32 n = 0; n < height; n++)
		{
			/* Away from the overlap, so no row is read after it was written. */
			const UINT32 row = dstY > srcY ? height - 1u - n : n;
			memmove(ctx->shadow + (size_t)(dstY + row) * stride + (size_t)dstX * 4u,
			        ctx->shadow + (size_t)(srcY + row) * stride + (size_t)srcX * 4u,
			        (size_t)width * 4u);
		}

		BYTE payload[12];
		put_u16(payload, (UINT16)srcX);
		put_u16(payload + 2, (UINT16)srcY);
		put_u16(payload + 4, (UINT16)width);
		put_u16(payload + 6, (UINT16)height);
		put_u16(payload + 8, (UINT16)dstX);
		put_u16(payload + 10, (UINT16)dstY);
		wire_send(ctx, "CPYR", payload, sizeof(payload));
		ctx->unshown = TRUE;
		ctx->copiedBytes += (UINT64)width * height * 4u;
		ctx->copiesSent++;
	}
}

static UINT tx_SurfaceToSurface(RdpgfxClientContext* gfx, const RDPGFX_SURFACE_TO_SURFACE_PDU* pdu)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		paint_lock(ctx, gfx);
		forward_copy(ctx, pdu);
		paint_unlock(ctx, gfx);
	}
	return gdi_SurfaceToSurfaceFn ? gdi_SurfaceToSurfaceFn(gfx, pdu) : CHANNEL_RC_OK;
}

/*
 * Records everything that changed in the frame that is ending, and pays it out
 * on a clock.
 *
 * A surface command is neither the only thing that changes a surface nor a
 * reliable description of what it changed. A desktop drawn without H.264 is
 * largely built out of orders that carry no bitmap at all -- a solid fill, a
 * copy from another surface, a blit from the bitmap cache -- and the one codec
 * that does carry bitmaps, progressive, reports its command rect as 0x0 and
 * keeps the real rects inside the bitstream. Forwarding each command's own rect
 * therefore sent the small ClearCodec updates and nothing else, which is the
 * block-by-block black desktop a host without the H.264 policy showed.
 *
 * The GDI already knows. Every one of those paths unions what it touched into
 * the surface's invalid region, and the region is complete at end of frame --
 * which is also the moment before the GDI paints it and clears it. So that is
 * read instead of second-guessed.
 *
 * Both paths run at once, because a Windows host mixes them: it encodes the
 * video-like part of the screen in H.264 and draws everything around it --
 * window chrome, text, the taskbar -- in ClearCodec and progressive. Treating
 * the first H.264 frame as proof that the whole desktop had moved to the fast
 * path froze everything except the one region that was moving.
 *
 * They do not collide. H.264 never reaches the GDI, so it never marks anything
 * invalid, and what is flushed here is by construction the part of the screen
 * the video is not carrying.
 *
 * The exception is a copy order that reads from a region the video painted:
 * this side has no pixels there, so it would blit blanks. That is a small and
 * self-healing artifact next to a desktop that stops repainting, and it is not
 * worth losing the rest of the screen to avoid.
 */
static pendingSurface* pending_for(termixContext* ctx, UINT16 surfaceId)
{
	pendingSurface* free_slot = NULL;
	for (UINT32 i = 0; i < MAX_TRACKED_SURFACES; i++)
	{
		pendingSurface* slot = &ctx->pending[i];
		if (slot->used && slot->id == surfaceId)
			return slot;
		if (!slot->used && !free_slot)
			free_slot = slot;
	}

	/* More surfaces than slots means dropping one, and a dropped region is a
	 * region that never repaints. Eight is far past what a session uses. */
	if (!free_slot)
		return NULL;

	free_slot->used = TRUE;
	free_slot->id = surfaceId;
	region16_init(&free_slot->region);
	return free_slot;
}

static void accumulate_invalid_regions(termixContext* ctx, RdpgfxClientContext* gfx)
{
	if (!gfx->GetSurfaceIds || !gfx->GetSurfaceData)
		return;

	UINT16* ids = NULL;
	UINT16 count = 0;
	if (gfx->GetSurfaceIds(gfx, &ids, &count) != CHANNEL_RC_OK || !ids)
		return;

	for (UINT16 i = 0; i < count; i++)
	{
		const gdiGfxSurface* surface = (const gdiGfxSurface*)gfx->GetSurfaceData(gfx, ids[i]);
		if (!surface || !surface->data || region16_is_empty(&surface->invalidRegion))
			continue;

		pendingSurface* slot = pending_for(ctx, ids[i]);
		if (!slot)
			continue;

		UINT32 nbRects = 0;
		const RECTANGLE_16* rects = region16_rects(&surface->invalidRegion, &nbRects);
		for (UINT32 r = 0; r < nbRects; r++)
			region16_union_rect(&slot->region, &slot->region, &rects[r]);
	}

	free(ids);
}

/*
 * Pays out what has been accumulated, at most once per flush interval.
 *
 * Called from the frame handler and from the event loop, because a repaint is
 * not always followed by another one: close a window and the server sends the
 * area behind it once and goes quiet. Flushing only on the next frame would
 * leave that last update sitting here until something else happened to move.
 */
static void flush_pending_regions(termixContext* ctx, RdpgfxClientContext* gfx, BOOL inFrame)
{
	if (!gfx || !has_pending_regions(ctx))
		return;

	const UINT64 now = GetTickCount64();
	/* Where a copy went is dirty too, and is already right: counted, every
	 * step of a dragged window looked like a repaint of all of it and waited
	 * for the clock. */
	const UINT64 owed = pending_bytes(ctx);
	const UINT64 expected = owed > ctx->copiedBytes ? owed - ctx->copiedBytes : 0;
	if (expected >= FLUSH_NOW_BYTES &&
	    (now - ctx->lastFlushTick < flush_interval(ctx) || browser_is_behind(ctx, now)))
		return;
	const UINT64 rawBefore = ctx->rectBytesRaw;
	ctx->copiedBytes = 0;

	for (UINT32 i = 0; i < MAX_TRACKED_SURFACES; i++)
	{
		pendingSurface* slot = &ctx->pending[i];
		if (!slot->used)
			continue;

		UINT32 nbRects = 0;
		const RECTANGLE_16* rects = region16_rects(&slot->region, &nbRects);
		for (UINT32 r = 0; r < nbRects; r++)
			send_surface_rect(ctx, gfx, slot->id, rects[r].left, rects[r].top, rects[r].right,
			                  rects[r].bottom);

		region16_clear(&slot->region);
	}

	/* What was sent, not what was dirty, decides whether this one counts
	 * against the clock and the browser. The clock runs from the start: with
	 * the encoding added, a server drawing 30 times a second lost a frame
	 * whenever that took half its interval. A browser that cannot keep up is
	 * what the answers are for. */
	const BOOL large = ctx->rectBytesRaw - rawBefore >= FLUSH_NOW_BYTES;
	if (large)
	{
		ctx->lastFlushTick = now;
		ctx->flushSeq++;
	}

	/* The browser shows a frame when it ends. Inside one, the server's own end
	 * follows; what the session loop sends has only this. */
	if (large || (!inFrame && ctx->unshown))
		send_frame_end(ctx, FLUSH_FRAME_BIT | ctx->flushSeq);
}

/*
 * The GDI painting its surfaces to its own desktop, which is also where it
 * forgets what changed on them.
 *
 * Inside a frame tx_EndFrame has already read that. A command outside any
 * frame gets here with nobody having looked, so it is collected, and the
 * session loop sends it.
 */
static UINT tx_UpdateSurfaces(RdpgfxClientContext* gfx)
{
	termixContext* ctx = g_session;
	if (ctx)
	{
		paint_lock(ctx, gfx);
		accumulate_invalid_regions(ctx, gfx);
		paint_unlock(ctx, gfx);
	}
	return gdi_UpdateSurfacesFn ? gdi_UpdateSurfacesFn(gfx) : CHANNEL_RC_OK;
}

/*
 * The pass-through.
 *
 * AVC420 is the simple case: cmd->extra is the bitstream exactly as it came off
 * the wire.
 *
 * AVC444 needs one decision. Asking for the 10.x capsets is the only way to get
 * H.264 out of a current Windows server, and those imply 4:4:4 -- which browser
 * decoders reject. But a 4:4:4 frame is carried as two ordinary AVC420 streams:
 * a full 4:2:0 picture plus an auxiliary one holding the extra chroma. Sending
 * the first and dropping the second yields 4:2:0, which is what CLAUDE.md asks
 * for, and keeps the bitstream untouched -- no decode, no re-encode.
 *
 * LC says which stream is in bitstream[0] (libfreerdp/codec/h264.c:572):
 *   0 - luma, with chroma in bitstream[1]
 *   1 - luma alone
 *   2 - chroma alone, and there is no luma to send
 *
 * The two views are not two streams. FreeRDP feeds both to one decoder, luma
 * then chroma (avc444_decompress: one subsystem->Decompress per view), because
 * the server encodes them as one H.264 sequence: a luma picture may reference
 * a chroma one. Dropping the chroma views -- as this did until 2026-11 --
 * breaks that chain on any server that sends them, and the luma pictures then
 * decode against references the decoder never had: stale windows, blocks and
 * shifted colours, measured on a Windows host sending 60 chroma views in 660
 * updates. The first host tried sent none, which is why it went unnoticed.
 *
 * So chroma views go out as AVCX: same payload as AVCF, decoded by the browser
 * to keep the chain whole and never painted -- the picture stays the 4:2:0
 * luma view, which is all a browser decoder can show anyway.
 */
static UINT tx_SurfaceCommand(RdpgfxClientContext* gfx, const RDPGFX_SURFACE_COMMAND* cmd)
{
	WINPR_UNUSED(gfx);
	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;

	if (cmd->codecId < ARRAYSIZE(ctx->codecCounts))
	{
		ctx->codecBytes[cmd->codecId] += cmd->length;
		if (ctx->codecCounts[cmd->codecId]++ == 0)
		{
			fprintf(stderr, "[%s] first %s surface command: %ux%u\n", TAG,
			        codec_name(cmd->codecId), (unsigned)cmd->width, (unsigned)cmd->height);
			fflush(stderr);
		}
	}
	else
		ctx->codecOther++;

	if (!ctx->serverDecode && cmd->codecId == RDPGFX_CODECID_AVC420)
		return send_avc_frame(ctx, cmd, (const RDPGFX_AVC420_BITMAP_STREAM*)cmd->extra, "AVCF");

	if (!ctx->serverDecode &&
	    (cmd->codecId == RDPGFX_CODECID_AVC444 || cmd->codecId == RDPGFX_CODECID_AVC444v2))
	{
		const RDPGFX_AVC444_BITMAP_STREAM* bs = (const RDPGFX_AVC444_BITMAP_STREAM*)cmd->extra;
		if (!bs)
			return CHANNEL_RC_OK;

		static BOOL loggedAvc444 = FALSE;
		if (!loggedAvc444)
		{
			loggedAvc444 = TRUE;
			fprintf(stderr,
			        "[%s] avc444: LC=%u luma=%u bytes/%u rects, chroma=%u bytes/%u rects, "
			        "cb1=%u, cmd %ux%u dest %u,%u-%u,%u\n",
			        TAG, bs->LC, bs->bitstream[0].length, bs->bitstream[0].meta.numRegionRects,
			        bs->bitstream[1].length, bs->bitstream[1].meta.numRegionRects,
			        bs->cbAvc420EncodedBitstream1, cmd->width, cmd->height, cmd->left, cmd->top,
			        cmd->right, cmd->bottom);
			fflush(stderr);
		}

		if (bs->LC == 2)
		{
			ctx->auxDecodeOnly++;
			return send_avc_frame(ctx, cmd, &bs->bitstream[0], "AVCX");
		}

		const UINT rc = send_avc_frame(ctx, cmd, &bs->bitstream[0], "AVCF");
		if (rc != CHANNEL_RC_OK || bs->LC != 0)
			return rc;

		/* LC=0: the chroma view follows the luma one, in that order. */
		ctx->auxDecodeOnly++;
		return send_avc_frame(ctx, cmd, &bs->bitstream[1], "AVCX");
	}

	/*
	 * Everything else: let the GDI decode it and forward the pixels.
	 *
	 * A Windows host only offers H.264 once the "Prioritize H.264/AVC 444"
	 * policy is on. Without it the desktop is drawn entirely in ClearCodec and
	 * progressive, and a passthrough that carries H.264 alone shows a black
	 * screen on a session where everything else works. So those commands go
	 * through the GDI, which already decodes them, and what they changed is
	 * sent as pixels.
	 *
	 * Not from here. The GDI records what a command touched, and the end of the
	 * frame sends that; sending the command's own rect as well put every
	 * ClearCodec update on the wire twice, the first time past the clock.
	 * H.264 never reaches the GDI.
	 */
	return gdi_SurfaceCommandFn ? gdi_SurfaceCommandFn(gfx, cmd) : CHANNEL_RC_OK;
}

/* ------------------------------------------------------------------ */
/* clipboard                                                           */
/* ------------------------------------------------------------------ */

/*
 * Text only, both directions.
 *
 * RDP does not push clipboard contents. Whoever copies announces which formats
 * they have, and the other side pulls the bytes only when something actually
 * pastes. So each direction is two exchanges:
 *
 *   remote copy  -> ServerFormatList -> we request CF_UNICODETEXT
 *                -> ServerFormatDataResponse -> CLIP frame to the browser
 *   browser copy -> CLIP frame -> we announce CF_UNICODETEXT
 *                -> ServerFormatDataRequest -> we answer with the text
 *
 * CF_UNICODETEXT is UTF-16 with a terminator; the wire format carries UTF-8,
 * so the conversion happens here rather than in the browser.
 *
 * Files work the same way with one more step: the format holds only names and
 * sizes, and whoever pastes then asks for the contents piece by piece.
 *
 *   remote copy  -> we request FileGroupDescriptorW -> FLST to the browser
 *                -> FGET for a piece -> ClientFileContentsRequest -> FGOT
 *   browser copy -> FOFR -> we announce FileGroupDescriptorW
 *                -> ServerFileContentsRequest -> FASK -> FDAT -> the answer
 *
 * Pictures are CF_DIB, which is raw pixels, so they cross the wire deflated:
 *
 *   remote copy  -> we request CF_DIB -> CIMG to the browser
 *   browser copy -> IOFR -> we announce CF_DIB
 *                -> ServerFormatDataRequest -> IASK -> IDAT -> the answer
 */

static UINT tx_cliprdr_send_format_list(termixContext* ctx)
{
	if (!ctx->cliprdr || !ctx->cliprdr->ClientFormatList)
		return CHANNEL_RC_OK;

	CLIPRDR_FORMAT format = { 0 };
	pthread_mutex_lock(&ctx->clipboardLock);
	const BOOL files = ctx->offeredFiles != NULL;
	const BOOL image = ctx->offeredImage;
	pthread_mutex_unlock(&ctx->clipboardLock);
	format.formatId = files ? FILE_LIST_FORMAT_ID : image ? CF_DIB : CF_UNICODETEXT;
	format.formatName = files ? FILE_LIST_FORMAT_NAME : NULL;

	CLIPRDR_FORMAT_LIST list = { 0 };
	list.common.msgType = CB_FORMAT_LIST;
	list.numFormats = 1;
	list.formats = &format;

	return ctx->cliprdr->ClientFormatList(ctx->cliprdr, &list);
}

/* What was copied on the remote side, for the browser to offer. No files means
 * something was copied that cannot be carried over.
 *
 *   u32 listId, u32 count, then per file:
 *   u32 sizeLow, u32 sizeHigh, u8 flags, u16 nameLength, name in UTF-8 */
#define REMOTE_FILE_DIRECTORY 1u
#define REMOTE_FILE_SIZE_KNOWN 2u

static void send_remote_files(termixContext* ctx, const FILEDESCRIPTORW* list, UINT32 count)
{
	/* A UTF-16 unit is at most three bytes of UTF-8. */
	const size_t room = 8 + (size_t)count * (11 + 260 * 3);
	BYTE* payload = (BYTE*)malloc(room);
	if (!payload)
		return;

	put_u32(payload, ctx->remoteListId);
	put_u32(payload + 4, count);
	size_t at = 8;
	for (UINT32 i = 0; i < count; i++)
	{
		const FILEDESCRIPTORW* file = &list[i];
		char name[260 * 3 + 1] = { 0 };
		WCHAR wide[261] = { 0 };
		memcpy(wide, file->cFileName, sizeof(file->cFileName));
		(void)ConvertWCharToUtf8(wide, name, sizeof(name));
		const size_t length = strnlen(name, sizeof(name) - 1);

		put_u32(payload + at, file->nFileSizeLow);
		put_u32(payload + at + 4, file->nFileSizeHigh);
		payload[at + 8] =
		    (BYTE)(((file->dwFlags & FD_ATTRIBUTES) &&
		                    (file->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		                ? REMOTE_FILE_DIRECTORY
		                : 0) |
		           ((file->dwFlags & FD_FILESIZE) ? REMOTE_FILE_SIZE_KNOWN : 0));
		put_u16(payload + at + 9, (UINT16)length);
		memcpy(payload + at + 11, name, length);
		at += 11 + length;
	}
	wire_send(ctx, "FLST", payload, (UINT32)at);
	free(payload);
}

/* The browser holds files to paste:
 *
 *   u32 offerId, u32 count, then per file:
 *   u32 sizeLow, u32 sizeHigh, u16 nameLength, name in UTF-8 */
static void offer_files(termixContext* ctx, const BYTE* payload, UINT32 length)
{
	if (!ctx->wantFiles || !ctx->serverFiles || length < 8)
		return;
	const UINT32 count = read_u32(payload + 4);
	if (count == 0 || count > MAX_CLIPBOARD_FILES)
		return;

	FILEDESCRIPTORW* list = (FILEDESCRIPTORW*)calloc(count, sizeof(FILEDESCRIPTORW));
	if (!list)
		return;

	BYTE* serialised = NULL;
	UINT32 serialisedLength = 0;
	size_t at = 8;
	UINT32 read = 0;
	for (; read < count && at + 10 <= length; read++)
	{
		FILEDESCRIPTORW* file = &list[read];
		const UINT16 nameLength = read_u16(payload + at + 8);
		char name[260 * 3 + 1];
		if (nameLength == 0 || nameLength >= sizeof(name) || at + 10 + nameLength > length)
			break;
		memcpy(name, payload + at + 10, nameLength);
		name[nameLength] = '\0';

		file->dwFlags = FD_ATTRIBUTES | FD_FILESIZE | FD_PROGRESSUI;
		file->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
		file->nFileSizeLow = read_u32(payload + at);
		file->nFileSizeHigh = read_u32(payload + at + 4);
		/* A folder is a name that ends in its separator. */
		if (name[nameLength - 1] == '\\')
		{
			name[nameLength - 1] = '\0';
			file->dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
		}
		if (ConvertUtf8ToWChar(name, file->cFileName, 260) <= 0)
			break;
		at += 10 + nameLength;
	}

	if (read == count)
		(void)cliprdr_serialize_file_list_ex(CB_STREAM_FILECLIP_ENABLED, list, count, &serialised,
		                                     &serialisedLength);
	free(list);
	if (!serialised)
	{
		fprintf(stderr, "[%s] %u offered files could not be announced\n", TAG, count);
		fflush(stderr);
		return;
	}

	pthread_mutex_lock(&ctx->clipboardLock);
	free(ctx->offeredFiles);
	ctx->offeredFiles = serialised;
	ctx->offeredFilesLength = serialisedLength;
	ctx->offerId = read_u32(payload);
	ctx->offeredImage = FALSE;
	pthread_mutex_unlock(&ctx->clipboardLock);

	fprintf(stderr, "[%s] clipboard: browser offers %u files\n", TAG, count);
	fflush(stderr);
	tx_cliprdr_send_format_list(ctx);
}

static void offer_image(termixContext* ctx)
{
	if (!ctx->wantImages)
		return;
	pthread_mutex_lock(&ctx->clipboardLock);
	free(ctx->offeredFiles);
	ctx->offeredFiles = NULL;
	ctx->offeredImage = TRUE;
	pthread_mutex_unlock(&ctx->clipboardLock);

	fprintf(stderr, "[%s] clipboard: browser offers a picture\n", TAG);
	fflush(stderr);
	tx_cliprdr_send_format_list(ctx);
}

/* The picture the server asked for: u32 length, then that much, deflated.
 * Empty when the browser no longer has it. */
static void answer_server_image(termixContext* ctx, const BYTE* payload, UINT32 length)
{
	pthread_mutex_lock(&ctx->clipboardLock);
	const BOOL asked = ctx->imageAsked;
	ctx->imageAsked = FALSE;
	pthread_mutex_unlock(&ctx->clipboardLock);
	if (!asked || !ctx->cliprdr || !ctx->cliprdr->ClientFormatDataResponse)
		return;

	BYTE* dib = NULL;
	uLongf size = length > 4 ? read_u32(payload) : 0;
	const UINT32 expected = (UINT32)size;
	if (size > 0 && size <= MAX_CLIPBOARD_IMAGE_BYTES && (dib = (BYTE*)malloc(size)) &&
	    (uncompress(dib, &size, payload + 4, length - 4) != Z_OK || size != expected))
	{
		free(dib);
		dib = NULL;
	}

	CLIPRDR_FORMAT_DATA_RESPONSE response = { 0 };
	response.common.msgType = CB_FORMAT_DATA_RESPONSE;
	response.common.msgFlags = dib ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
	response.common.dataLen = dib ? expected : 0;
	response.requestedFormatData = dib;
	ctx->cliprdr->ClientFormatDataResponse(ctx->cliprdr, &response);
	free(dib);
}

/* A picture copied on the remote side, the same way round. */
static void send_remote_image(termixContext* ctx, const BYTE* dib, UINT32 length)
{
	uLongf packed = compressBound(length);
	BYTE* payload = (BYTE*)malloc(4 + packed);
	if (!payload)
		return;
	put_u32(payload, length);
	/* The fastest level: a screen is flat enough for it, and the viewer is
	 * waiting to paste. */
	if (compress2(payload + 4, &packed, dib, length, 1) == Z_OK &&
	    4 + packed <= MAX_FRAME_PAYLOAD)
		wire_send(ctx, "CIMG", payload, (UINT32)(4 + packed));
	else
		send_remote_files(ctx, NULL, 0);
	free(payload);
}

/* A piece of a file is wanted by the browser. No length asks for the size.
 *
 *   u32 streamId, u32 listId, u32 index, u32 positionLow, u32 positionHigh,
 *   u32 length */
static void request_remote_piece(termixContext* ctx, const BYTE* payload)
{
	const UINT32 listId = read_u32(payload + 4);
	const UINT32 wanted = read_u32(payload + 20);
	CLIPRDR_FILE_CONTENTS_REQUEST request = { 0 };
	request.common.msgType = CB_FILECONTENTS_REQUEST;
	request.streamId = read_u32(payload);
	request.listIndex = read_u32(payload + 8);
	request.dwFlags = wanted ? FILECONTENTS_RANGE : FILECONTENTS_SIZE;
	request.nPositionLow = read_u32(payload + 12);
	request.nPositionHigh = read_u32(payload + 16);
	request.cbRequested = wanted ? wanted : 8;
	request.haveClipDataId = ctx->serverLocks;
	request.clipDataId = listId;

	/* Without a pin there is only the newest list, and an older index would
	 * name another file. */
	const BOOL gone = !ctx->serverLocks && listId != ctx->remoteListId;
	if (!ctx->wantFiles || gone || !ctx->cliprdr || !ctx->cliprdr->ClientFileContentsRequest ||
	    ctx->cliprdr->ClientFileContentsRequest(ctx->cliprdr, &request) != CHANNEL_RC_OK)
	{
		BYTE refused[5] = { 0 };
		put_u32(refused, request.streamId);
		wire_send(ctx, "FGOT", refused, sizeof(refused));
	}
}

/* The browser is done with a list it was offered. */
static void release_remote_files(termixContext* ctx, UINT32 listId)
{
	if (!ctx->serverLocks || !ctx->cliprdr || !ctx->cliprdr->ClientUnlockClipboardData)
		return;
	CLIPRDR_UNLOCK_CLIPBOARD_DATA unlock = { 0 };
	unlock.common.msgType = CB_UNLOCK_CLIPDATA;
	unlock.clipDataId = listId;
	ctx->cliprdr->ClientUnlockClipboardData(ctx->cliprdr, &unlock);
}

/* A piece the browser asked for: u32 streamId, u8 whether it came, bytes. */
static UINT tx_cliprdr_ServerFileContentsResponse(CliprdrClientContext* context,
                                                  const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;

	const BOOL ok = !(response->common.msgFlags & CB_RESPONSE_FAIL) &&
	                response->cbRequested <= MAX_FRAME_PAYLOAD - 5 &&
	                (response->requestedData || response->cbRequested == 0);
	BYTE head[5];
	put_u32(head, response->streamId);
	head[4] = ok ? 1 : 0;
	wire_send_parts(ctx, "FGOT", head, sizeof(head), response->requestedData,
	                ok ? response->cbRequested : 0);
	return CHANNEL_RC_OK;
}

static void answer_server_piece(termixContext* ctx, UINT32 streamId, BOOL ok, const BYTE* data,
                                UINT32 length)
{
	if (!ctx->cliprdr || !ctx->cliprdr->ClientFileContentsResponse)
		return;
	CLIPRDR_FILE_CONTENTS_RESPONSE response = { 0 };
	response.common.msgType = CB_FILECONTENTS_RESPONSE;
	response.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
	response.streamId = streamId;
	response.cbRequested = ok ? length : 0;
	response.requestedData = ok ? data : NULL;
	ctx->cliprdr->ClientFileContentsResponse(ctx->cliprdr, &response);
}

/* The server is pasting the browser's files and wants a piece of one. The
 * browser has it, so the answer comes later, as FDAT.
 *
 *   u32 streamId, u32 offerId, u32 index, u32 positionLow, u32 positionHigh,
 *   u32 length -- none when it is the size that is asked for */
static UINT tx_cliprdr_ServerFileContentsRequest(CliprdrClientContext* context,
                                                 const CLIPRDR_FILE_CONTENTS_REQUEST* request)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;

	const BOOL size = (request->dwFlags & FILECONTENTS_SIZE) != 0;
	pthread_mutex_lock(&ctx->clipboardLock);
	UINT32 offerId = ctx->offerId;
	if (request->haveClipDataId)
		for (UINT32 i = 0; i < MAX_PINNED_OFFERS; i++)
			if (ctx->pinned[i].used && ctx->pinned[i].clipDataId == request->clipDataId)
				offerId = ctx->pinned[i].offerId;
	pthread_mutex_unlock(&ctx->clipboardLock);

	if (!ctx->wantFiles || offerId == 0 ||
	    (!size && (request->cbRequested == 0 || request->cbRequested > MAX_FRAME_PAYLOAD - 5)))
	{
		answer_server_piece(ctx, request->streamId, FALSE, NULL, 0);
		return CHANNEL_RC_OK;
	}

	BYTE payload[24];
	put_u32(payload, request->streamId);
	put_u32(payload + 4, offerId);
	put_u32(payload + 8, request->listIndex);
	put_u32(payload + 12, size ? 0 : request->nPositionLow);
	put_u32(payload + 16, size ? 0 : request->nPositionHigh);
	put_u32(payload + 20, size ? 0 : request->cbRequested);
	wire_send(ctx, "FASK", payload, sizeof(payload));
	return CHANNEL_RC_OK;
}

static UINT tx_cliprdr_ServerLockClipboardData(CliprdrClientContext* context,
                                               const CLIPRDR_LOCK_CLIPBOARD_DATA* lock)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;
	pthread_mutex_lock(&ctx->clipboardLock);
	for (UINT32 i = 0; i < MAX_PINNED_OFFERS; i++)
	{
		if (ctx->pinned[i].used && ctx->pinned[i].clipDataId != lock->clipDataId)
			continue;
		ctx->pinned[i].used = TRUE;
		ctx->pinned[i].clipDataId = lock->clipDataId;
		ctx->pinned[i].offerId = ctx->offerId;
		break;
	}
	pthread_mutex_unlock(&ctx->clipboardLock);
	return CHANNEL_RC_OK;
}

static UINT tx_cliprdr_ServerUnlockClipboardData(CliprdrClientContext* context,
                                                 const CLIPRDR_UNLOCK_CLIPBOARD_DATA* unlock)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;
	pthread_mutex_lock(&ctx->clipboardLock);
	for (UINT32 i = 0; i < MAX_PINNED_OFFERS; i++)
		if (ctx->pinned[i].clipDataId == unlock->clipDataId)
			ctx->pinned[i].used = FALSE;
	pthread_mutex_unlock(&ctx->clipboardLock);
	return CHANNEL_RC_OK;
}

static UINT tx_cliprdr_ServerCapabilities(CliprdrClientContext* context,
                                          const CLIPRDR_CAPABILITIES* caps)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx || !caps->capabilitySets || caps->cCapabilitiesSets == 0)
		return CHANNEL_RC_OK;
	const CLIPRDR_GENERAL_CAPABILITY_SET* general =
	    (const CLIPRDR_GENERAL_CAPABILITY_SET*)caps->capabilitySets;
	ctx->serverFiles = (general->generalFlags & CB_STREAM_FILECLIP_ENABLED) != 0;
	ctx->serverLocks = (general->generalFlags & CB_CAN_LOCK_CLIPDATA) != 0;
	fprintf(stderr, "[%s] clipboard: files %s, host %s them%s\n", TAG,
	        ctx->wantFiles ? "on" : "off", ctx->serverFiles ? "allows" : "does not allow",
	        ctx->serverLocks ? ", pins" : "");
	fflush(stderr);
	/* Whether offering files makes sense at all: the setting and the server's
	 * own policy are not known to the browser otherwise. */
	const BYTE usable = ctx->wantFiles && ctx->serverFiles;
	wire_send(ctx, "FCAP", &usable, 1);
	return CHANNEL_RC_OK;
}

/* The server is ready to talk. Announce what this client can do, then say the
 * clipboard is currently empty -- announcing text we do not have would make a
 * paste on the remote side hang waiting for bytes. */
static UINT tx_cliprdr_MonitorReady(CliprdrClientContext* context,
                                    const CLIPRDR_MONITOR_READY* ready)
{
	WINPR_UNUSED(ready);

	CLIPRDR_GENERAL_CAPABILITY_SET general = { 0 };
	general.capabilitySetType = CB_CAPSTYPE_GENERAL;
	general.capabilitySetLength = 12;
	general.version = CB_CAPS_VERSION_2;
	general.generalFlags = CB_USE_LONG_FORMAT_NAMES;
	if (g_session && g_session->wantFiles)
		general.generalFlags |=
		    CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS | CB_CAN_LOCK_CLIPDATA;

	CLIPRDR_CAPABILITIES caps = { 0 };
	caps.cCapabilitiesSets = 1;
	caps.capabilitySets = (CLIPRDR_CAPABILITY_SET*)&general;

	if (context->ClientCapabilities)
	{
		const UINT rc = context->ClientCapabilities(context, &caps);
		if (rc != CHANNEL_RC_OK)
			return rc;
	}

	CLIPRDR_FORMAT_LIST empty = { 0 };
	empty.common.msgType = CB_FORMAT_LIST;
	empty.numFormats = 0;
	empty.formats = NULL;
	return context->ClientFormatList ? context->ClientFormatList(context, &empty)
	                                 : CHANNEL_RC_OK;
}

/* Something was copied on the remote side. Acknowledge the list, then ask for
 * the text if it is on offer. */
static UINT tx_cliprdr_ServerFormatList(CliprdrClientContext* context,
                                        const CLIPRDR_FORMAT_LIST* formatList)
{
	CLIPRDR_FORMAT_LIST_RESPONSE response = { 0 };
	response.common.msgType = CB_FORMAT_LIST_RESPONSE;
	response.common.msgFlags = CB_RESPONSE_OK;

	if (context->ClientFormatListResponse)
	{
		const UINT rc = context->ClientFormatListResponse(context, &response);
		if (rc != CHANNEL_RC_OK)
			return rc;
	}

	termixContext* ctx = g_session;
	if (!ctx)
		return CHANNEL_RC_OK;

	UINT32 text = 0;
	UINT32 files = 0;
	UINT32 image = 0;
	for (UINT32 i = 0; i < formatList->numFormats; i++)
	{
		const UINT32 id = formatList->formats[i].formatId;
		const char* name = formatList->formats[i].formatName;
		if (id == CF_UNICODETEXT)
			text = id;
		/* CF_TEXT is the fallback: still text, just in the server's codepage. */
		else if (id == CF_TEXT && text == 0)
			text = id;
		else if (name && strcmp(name, FILE_LIST_FORMAT_NAME) == 0)
			files = id;
		else if (id == CF_DIB)
			image = id;
	}
	if (!ctx->wantImages)
		image = 0;
	if (!ctx->wantFiles || !ctx->serverFiles)
		files = 0;

	/* The browser is told about every copy, transferable or not: until the
	 * viewer copies something of their own, this is the newer clipboard and
	 * must not be replaced by theirs. */
	if (ctx->wantFiles && formatList->numFormats > 0 && files == 0 && text == 0 && image == 0)
		send_remote_files(ctx, NULL, 0);

	/* Text before a picture: an office program offers both for the same thing,
	 * and there the picture is the lesser one. */
	const UINT32 wanted = files ? files : text ? text : image;
	if (wanted == 0 || !context->ClientFormatDataRequest)
		return CHANNEL_RC_OK;

	/* Pinned before it is asked for, so that what is copied next does not take
	 * these files away from a browser that is still saving them. */
	if (files)
	{
		ctx->remoteListId++;
		if (ctx->serverLocks && context->ClientLockClipboardData)
		{
			CLIPRDR_LOCK_CLIPBOARD_DATA lock = { 0 };
			lock.common.msgType = CB_LOCK_CLIPDATA;
			lock.clipDataId = ctx->remoteListId;
			context->ClientLockClipboardData(context, &lock);
		}
	}

	if (ctx->awaitedCount == MAX_AWAITED)
		return CHANNEL_RC_OK;
	ctx->awaited[ctx->awaitedCount++] = files ? AWAIT_FILES : text ? AWAIT_TEXT : AWAIT_IMAGE;

	CLIPRDR_FORMAT_DATA_REQUEST request = { 0 };
	request.common.msgType = CB_FORMAT_DATA_REQUEST;
	request.requestedFormatId = wanted;
	return context->ClientFormatDataRequest(context, &request);
}

/* The remote text arrived. */
static UINT tx_cliprdr_ServerFormatDataResponse(
    CliprdrClientContext* context, const CLIPRDR_FORMAT_DATA_RESPONSE* response)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (!ctx || !response)
		return CHANNEL_RC_OK;

	BOOL files = FALSE;
	BOOL image = FALSE;
	if (ctx->awaitedCount > 0)
	{
		files = ctx->awaited[0] == AWAIT_FILES;
		image = ctx->awaited[0] == AWAIT_IMAGE;
		ctx->awaitedCount--;
		memmove(ctx->awaited, ctx->awaited + 1, ctx->awaitedCount * sizeof(ctx->awaited[0]));
	}
	if (response->common.msgFlags & CB_RESPONSE_FAIL)
		return CHANNEL_RC_OK;

	const UINT32 length = response->common.dataLen;
	if (files)
	{
		FILEDESCRIPTORW* list = NULL;
		UINT32 count = 0;
		if (length >= 4 && response->requestedFormatData &&
		    cliprdr_parse_file_list(response->requestedFormatData, length, &list, &count) ==
		        NO_ERROR &&
		    list && count > 0 && count <= MAX_CLIPBOARD_FILES)
		{
			fprintf(stderr, "[%s] clipboard: host offers %u files\n", TAG, count);
			fflush(stderr);
			send_remote_files(ctx, list, count);
		}
		free(list);
		return CHANNEL_RC_OK;
	}
	if (image)
	{
		if (length > 40 && length <= MAX_CLIPBOARD_IMAGE_BYTES && response->requestedFormatData)
			send_remote_image(ctx, response->requestedFormatData, length);
		return CHANNEL_RC_OK;
	}
	if (length == 0 || length > MAX_CLIPBOARD_BYTES || !response->requestedFormatData)
		return CHANNEL_RC_OK;

	/* dataLen counts bytes; CF_UNICODETEXT is UTF-16, terminator included. */
	char* utf8 = ConvertWCharNToUtf8Alloc((const WCHAR*)response->requestedFormatData,
	                                      length / sizeof(WCHAR), NULL);
	if (!utf8)
		return CHANNEL_RC_OK;

	wire_send(ctx, "CLIP", utf8, (UINT32)strlen(utf8));
	free(utf8);
	return CHANNEL_RC_OK;
}

/* Something on the remote side is pasting and wants what the browser copied. */
static UINT tx_cliprdr_ServerFormatDataRequest(CliprdrClientContext* context,
                                               const CLIPRDR_FORMAT_DATA_REQUEST* request)
{
	termixContext* ctx = g_session;
	CLIPRDR_FORMAT_DATA_RESPONSE response = { 0 };
	response.common.msgType = CB_FORMAT_DATA_RESPONSE;

	if (ctx && request->requestedFormatId == FILE_LIST_FORMAT_ID)
	{
		BYTE* list = NULL;
		UINT32 length = 0;
		pthread_mutex_lock(&ctx->clipboardLock);
		if (ctx->offeredFiles && (list = (BYTE*)malloc(ctx->offeredFilesLength)))
		{
			length = ctx->offeredFilesLength;
			memcpy(list, ctx->offeredFiles, length);
		}
		pthread_mutex_unlock(&ctx->clipboardLock);

		response.common.msgFlags = list ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
		response.common.dataLen = length;
		response.requestedFormatData = list;
		const UINT rc = context->ClientFormatDataResponse
		                    ? context->ClientFormatDataResponse(context, &response)
		                    : CHANNEL_RC_OK;
		free(list);
		return rc;
	}

	if (ctx && request->requestedFormatId == CF_DIB)
	{
		pthread_mutex_lock(&ctx->clipboardLock);
		const BOOL ask = ctx->offeredImage && !ctx->imageAsked;
		if (ask)
			ctx->imageAsked = TRUE;
		pthread_mutex_unlock(&ctx->clipboardLock);
		/* Answered when the browser has sent it, as IDAT. */
		if (ask)
		{
			wire_send(ctx, "IASK", NULL, 0);
			return CHANNEL_RC_OK;
		}
	}

	WCHAR* wide = NULL;
	size_t wideLength = 0;

	if (ctx && request->requestedFormatId == CF_UNICODETEXT)
	{
		pthread_mutex_lock(&ctx->clipboardLock);
		if (ctx->outgoingClipboard)
			wide = ConvertUtf8ToWCharAlloc(ctx->outgoingClipboard, &wideLength);
		pthread_mutex_unlock(&ctx->clipboardLock);
	}

	if (!wide)
	{
		response.common.msgFlags = CB_RESPONSE_FAIL;
		response.common.dataLen = 0;
		response.requestedFormatData = NULL;
	}
	else
	{
		response.common.msgFlags = CB_RESPONSE_OK;
		/* The terminator travels with the data; a paste target that trusts
		 * dataLen alone would otherwise read one character short. */
		response.common.dataLen = (UINT32)((wideLength + 1) * sizeof(WCHAR));
		response.requestedFormatData = (const BYTE*)wide;
	}

	const UINT rc = context->ClientFormatDataResponse
	                    ? context->ClientFormatDataResponse(context, &response)
	                    : CHANNEL_RC_OK;
	free(wide);
	return rc;
}

/*
 * RDP desktop dimensions must be even and within 200..8192; a browser surface
 * is neither by nature. An odd size is accepted at connect time and then the
 * server drops the session a couple of seconds later, which surfaces as a
 * clean EOF on the transport rather than anything that names the real cause.
 */
static UINT32 sanitize_dimension(UINT32 value, UINT32 fallback)
{
	if (value < 200 || value > 8192)
		value = fallback;
	return value & ~1u;
}

/*
 * Asks the server for a desktop of the size the browser now has.
 *
 * What comes back is an ordinary reset of the graphics, which already reaches
 * the browser as a new HELO. A server without the channel keeps the size it
 * has and the browser goes on scaling it, as every session did before.
 */
static void send_wanted_size(termixContext* ctx)
{
	pthread_mutex_lock(&ctx->dispLock);
	if (ctx->disp && ctx->dispReady && ctx->wantedWidth && ctx->wantedHeight &&
	    (ctx->wantedWidth != ctx->desktopWidth || ctx->wantedHeight != ctx->desktopHeight))
	{
		DISPLAY_CONTROL_MONITOR_LAYOUT layout = { 0 };
		layout.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
		layout.Width = ctx->wantedWidth;
		layout.Height = ctx->wantedHeight;
		layout.Orientation = ORIENTATION_LANDSCAPE;
		layout.DesktopScaleFactor = 100;
		layout.DeviceScaleFactor = 100;
		const UINT rc = ctx->disp->SendMonitorLayout(ctx->disp, 1, &layout);
		fprintf(stderr, "[%s] asked for %ux%u (rc=%u)\n", TAG, layout.Width, layout.Height, rc);
		fflush(stderr);
	}
	pthread_mutex_unlock(&ctx->dispLock);
}

static UINT tx_DisplayControlCaps(DispClientContext* disp, UINT32 maxMonitors, UINT32 factorA,
                                  UINT32 factorB)
{
	termixContext* ctx = g_session;
	WINPR_UNUSED(disp);
	fprintf(stderr, "[%s] display control: up to %u monitors, area %ux%u\n", TAG, maxMonitors,
	        factorA, factorB);
	fflush(stderr);
	if (ctx)
	{
		pthread_mutex_lock(&ctx->dispLock);
		ctx->dispReady = TRUE;
		pthread_mutex_unlock(&ctx->dispLock);
		/* The window may have changed while the session was still starting. */
		send_wanted_size(ctx);
	}
	return CHANNEL_RC_OK;
}

static void tx_OnChannelConnected(void* context, const ChannelConnectedEventArgs* e)
{
	if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0)
	{
		CliprdrClientContext* cliprdr = (CliprdrClientContext*)e->pInterface;
		if (g_session)
			g_session->cliprdr = cliprdr;

		cliprdr->MonitorReady = tx_cliprdr_MonitorReady;
		cliprdr->ServerFormatList = tx_cliprdr_ServerFormatList;
		cliprdr->ServerFormatDataRequest = tx_cliprdr_ServerFormatDataRequest;
		cliprdr->ServerFormatDataResponse = tx_cliprdr_ServerFormatDataResponse;
		cliprdr->ServerCapabilities = tx_cliprdr_ServerCapabilities;
		cliprdr->ServerFileContentsRequest = tx_cliprdr_ServerFileContentsRequest;
		cliprdr->ServerFileContentsResponse = tx_cliprdr_ServerFileContentsResponse;
		cliprdr->ServerLockClipboardData = tx_cliprdr_ServerLockClipboardData;
		cliprdr->ServerUnlockClipboardData = tx_cliprdr_ServerUnlockClipboardData;

		fprintf(stderr, "[%s] clipboard channel attached\n", TAG);
		fflush(stderr);
		return;
	}

	if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		DispClientContext* disp = (DispClientContext*)e->pInterface;
		disp->DisplayControlCaps = tx_DisplayControlCaps;
		if (g_session)
		{
			pthread_mutex_lock(&g_session->dispLock);
			g_session->disp = disp;
			pthread_mutex_unlock(&g_session->dispLock);
		}
		return;
	}

	if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0)
	{
		/* Let the GDI take the channel first, then take back only what the
		 * pass-through needs. */
		freerdp_client_OnChannelConnectedEventHandler(context, e);

		RdpgfxClientContext* gfx = (RdpgfxClientContext*)e->pInterface;
		if (g_session)
			g_session->gfx = gfx;

		/* A server may close this channel and open it again, which xrdp does for
		 * every new desktop size. The slots the GDI does not fill still hold our
		 * own handler then, and one that is its own predecessor never returns. */
#define TAKE_SLOT(name)                               \
	do                                                \
	{                                                 \
		if (gfx->name != tx_##name)                   \
			gdi_##name##Fn = gfx->name;               \
		gfx->name = tx_##name;                        \
	} while (0)

		TAKE_SLOT(CapsConfirm);
		TAKE_SLOT(ResetGraphics);
		TAKE_SLOT(CreateSurface);
		TAKE_SLOT(DeleteSurface);
		TAKE_SLOT(MapSurfaceToOutput);
		TAKE_SLOT(StartFrame);
		TAKE_SLOT(EndFrame);
		/* DeactivateClientDecoding leaves this null, which is why the frames
		 * can be taken without the library ever decoding one. */
		TAKE_SLOT(SurfaceCommand);
		TAKE_SLOT(SurfaceToSurface);
		TAKE_SLOT(UpdateSurfaces);
#undef TAKE_SLOT

		fprintf(stderr, "[%s] graphics pipeline attached (gdi bookkeeping + avc420 passthrough)\n",
		        TAG);
		fflush(stderr);
	}
	else
		freerdp_client_OnChannelConnectedEventHandler(context, e);
}

static void tx_OnChannelDisconnected(void* context, const ChannelDisconnectedEventArgs* e)
{
	if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0 && g_session)
	{
		pthread_mutex_lock(&g_session->paintLock);
		g_session->gfx = NULL;
		pthread_mutex_unlock(&g_session->paintLock);
	}
	if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		if (g_session)
		{
			pthread_mutex_lock(&g_session->dispLock);
			g_session->disp = NULL;
			g_session->dispReady = FALSE;
			pthread_mutex_unlock(&g_session->dispLock);
		}
		return;
	}

	freerdp_client_OnChannelDisconnectedEventHandler(context, e);
}

/* ------------------------------------------------------------------ */
/* connection lifecycle                                                */
/* ------------------------------------------------------------------ */

static BOOL tx_pre_connect(freerdp* instance)
{
	rdpContext* context = instance->context;
	rdpSettings* settings = context->settings;

	/* Advertising AVC444 is what puts the CAPVERSION_10.x sets on the wire:
	 * FreeRDP gates them behind "if (!GfxH264 || GfxAVC444)" (rdpgfx_main.c),
	 * so asking for AVC420 alone advertises only 8.0 and 8.1. A current Windows
	 * server answers that with 8.0, which has no H.264 at all -- measured
	 * against Windows 11: 8.0 confirmed, nothing but ClearCodec and progressive
	 * arrived. With the 10.x sets it confirms 10.7 and sends H.264.
	 *
	 * 4:4:4 is not what gets rendered, though. tx_SurfaceCommand forwards only
	 * the luma stream of an AVC444 frame, which is an ordinary 4:2:0 picture, so
	 * the browser still receives something it can decode and the bitstream is
	 * still never touched. BRIDGE_GFX_AVC444=0 restores AVC420-only for
	 * servers that do offer H.264 on 8.1. */
	const char* avc444Env = getenv("BRIDGE_GFX_AVC444");
	const BOOL wantAvc444 = !(avc444Env && avc444Env[0] == '0');
	if (!wantAvc444)
	{
		fprintf(stderr, "[%s] BRIDGE_GFX_AVC444=0: advertising 8.0/8.1 only\n", TAG);
		fflush(stderr);
	}

	if (!freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, wantAvc444) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444v2, wantAvc444) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressive, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxSmallCache, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxThinClient, FALSE))
		return FALSE;

	if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
		return FALSE;

	if (!freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE))
		return FALSE;

	/* Text clipboard. Files and images need CLIPRDR's file contents protocol,
	 * which is a separate feature rather than a larger buffer. */
	if (!freerdp_settings_set_bool(settings, FreeRDP_RedirectClipboard, TRUE))
		return FALSE;

	/*
	 * Remote audio, through a device that plays nowhere.
	 *
	 * "termix" is the subsystem name FreeRDP resolves to
	 * librdpsnd-client-termix.so, which forwards the samples to this process
	 * instead of to a sound card. BRIDGE_AUDIO=0 leaves the channel unasked for.
	 *
	 * DeviceRedirection has to be on for rdpsnd to register at all -- the sound
	 * channel rides on rdpdr's announcement even though no device is redirected.
	 */
	const char* audioEnv = getenv("BRIDGE_AUDIO");
	if (!(audioEnv && audioEnv[0] == '0'))
	{
		/* Both registrations, because FreeRDP runs rdpsnd over the dynamic channel
		 * when the server offers one and over the static channel otherwise -- and
		 * the subsystem argument only reaches the one it actually used. Setting
		 * just the static one left the dynamic channel to pick a device by
		 * itself, which it did: ALSA, in a container with no sound card. */
		const char* args[] = { "rdpsnd", "sys:termix" };
		if (!freerdp_client_add_static_channel(settings, ARRAYSIZE(args), args) ||
		    !freerdp_client_add_dynamic_channel(settings, ARRAYSIZE(args), args) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_DeviceRedirection, TRUE) ||
		    !freerdp_settings_set_bool(settings, FreeRDP_AudioPlayback, TRUE))
		{
			/* Not fatal. A session without sound is a session; refusing to connect
			 * because of it would trade the whole desktop for the audio. */
			fprintf(stderr, "[%s] could not enable audio; continuing without it\n", TAG);
			fflush(stderr);
		}
	}

	/*
	 * Printing, to a file rather than to paper.
	 *
	 * "termix" resolves to libprinter-client-termix.so, which announces one
	 * printer under the name of a PostScript driver and hands the job here
	 * instead of to a queue. The host asks for it; BRIDGE_PRINTER forces it on
	 * or off for the whole bridge.
	 */
	/*
	 * Somewhere writable to keep per-printer settings.
	 *
	 * The printer channel saves each printer's name and driver under
	 * FreeRDP_ConfigPath before it will register the device, and it creates the
	 * directory to do so. That defaults under the user's home, and this
	 * container's user deliberately has none -- so the save failed, and it fails
	 * without logging anything, which is how a missing home directory came to
	 * present itself as "the connection could not be made".
	 */
	if (!freerdp_settings_set_string(settings, FreeRDP_ConfigPath, "/tmp/termix-freerdp"))
		return FALSE;

	/* The host's choice, unless the deployment has overridden it either way. */
	const char* printerEnv = getenv("BRIDGE_PRINTER");
	const BOOL wantPrinter = printerEnv && printerEnv[0]
	                             ? printerEnv[0] == '1'
	                             : (g_session && g_session->wantPrinter);
	/* Asking for a printer whose driver is missing does not fail the printer --
	 * it fails rdpdr, which takes the whole connection with it. Checking first
	 * turns a build that shipped without the plugin into a session with no
	 * printer rather than no session. */
	const BOOL printerAvailable =
	    access("/usr/local/lib/freerdp3/libprinter-client-termix.so", R_OK) == 0;
	if (!printerAvailable)
	{
		fprintf(stderr, "[%s] printer driver not installed; continuing without printing\n", TAG);
		fflush(stderr);
	}
	/*
	 * Off unless asked for, and that is not timidity.
	 *
	 * Printing rides on rdpdr, and rdpdr is not optional to a session: when its
	 * device fails to load, FreeRDP fails post-connect and the whole connection
	 * goes with it. So the cost of a printer that does not work is not a missing
	 * printer -- it is a desktop nobody can reach. Until this has been proven
	 * against more than one Windows build, that risk belongs behind a switch
	 * rather than in front of every session.
	 */
	if (printerAvailable && wantPrinter)
	{
		/* Name, then driver. The backend is the half after the colon, which the
		 * channel strips before telling Windows what driver it is talking to --
		 * and what Windows is told decides whether the job arrives as PostScript
		 * or as XPS this side could not read. */
		const char* args[] = { "printer", "Termix", "MS Publisher Imagesetter:termix" };
		if (!freerdp_client_add_device_channel(settings, ARRAYSIZE(args), args))
	{
			fprintf(stderr, "[%s] could not enable printing; continuing without it\n", TAG);
			fflush(stderr);
		}
	}

	/* There is no client-side bitrate or frame rate knob in RDP: the server's
	 * encoder decides, which is the whole point of a pass-through. What the
	 * client does get to say is how much network it assumes, and Windows picks
	 * quality and frame rate from that.
	 *
	 * freerdp_set_connection_type does the whole job -- the field plus the
	 * visual settings that go with it. Setting the field by hand skips those.
	 *
	 * NetworkAutoDetect is deliberately left alone. Forcing it off alongside a
	 * LAN hint killed every session immediately after the first surface
	 * command, and FreeRDP itself pairs CONNECTION_TYPE_LAN with autodetect
	 * still on (client/common/cmdline.c), so turning it off was never part of
	 * what a connection type means. */
	const char* networkEnv = getenv("BRIDGE_RDP_NETWORK");
	if (networkEnv && *networkEnv)
	{
		UINT32 connectionType = 0;
		if (strcmp(networkEnv, "lan") == 0)
			connectionType = CONNECTION_TYPE_LAN;
		else if (strcmp(networkEnv, "broadband") == 0)
			connectionType = CONNECTION_TYPE_BROADBAND_HIGH;
		else if (strcmp(networkEnv, "wan") == 0)
			connectionType = CONNECTION_TYPE_WAN;
		else if (strcmp(networkEnv, "modem") == 0)
			connectionType = CONNECTION_TYPE_MODEM;
		else if (strcmp(networkEnv, "auto") == 0)
			connectionType = CONNECTION_TYPE_AUTODETECT;

		if (connectionType == 0)
			fprintf(stderr, "[%s] BRIDGE_RDP_NETWORK='%s' not recognised, ignoring\n", TAG,
			        networkEnv);
		else if (!freerdp_set_connection_type(settings, connectionType))
			return FALSE;
		else
			fprintf(stderr, "[%s] network hint '%s' (type=%u)\n", TAG, networkEnv, connectionType);
		fflush(stderr);
	}

	/* Frame acknowledgement is the other thing that paces a session. By default
	 * every frame is acknowledged, so the server waits for the round trip
	 * before it gets far ahead, and the ceiling becomes a function of latency
	 * rather than of encoder speed. Suspending acks tells the server to stop
	 * waiting.
	 *
	 * That is a trade, not a free win: acks are also the back-pressure. With
	 * them suspended a browser that cannot keep up gets frames queued at it
	 * instead of the server slowing down, which trades frame rate for latency.
	 * Off by default until measured. */
	if (getenv("BRIDGE_GFX_SUSPEND_ACK"))
	{
		if (!freerdp_settings_set_bool(settings, FreeRDP_GfxSuspendFrameAck, TRUE))
			return FALSE;
		fprintf(stderr, "[%s] frame acks suspended\n", TAG);
		fflush(stderr);
	}

	/* A non-zero filter would drop capsets before they are ever advertised,
	 * which would look identical to a server refusing them. */
	fprintf(stderr,
	        "[%s] gfx caps filter=0x%08X avc444=%s connection=%u autodetect=%s suspendack=%s\n", TAG,
	        freerdp_settings_get_uint32(settings, FreeRDP_GfxCapsFilter), wantAvc444 ? "yes" : "no",
	        freerdp_settings_get_uint32(settings, FreeRDP_ConnectionType),
	        freerdp_settings_get_bool(settings, FreeRDP_NetworkAutoDetect) ? "on" : "off",
	        freerdp_settings_get_bool(settings, FreeRDP_GfxSuspendFrameAck) ? "yes" : "no");
	fflush(stderr);

	/* These return an int and signal failure with a negative value; treating
	 * the result as a boolean rejects the success case. */
	if (PubSub_SubscribeChannelConnected(context->pubSub, tx_OnChannelConnected) < 0)
		return FALSE;
	if (PubSub_SubscribeChannelDisconnected(context->pubSub, tx_OnChannelDisconnected) < 0)
		return FALSE;

	return TRUE;
}

/* ------------------------------------------------------------------ */
/* pointer                                                             */
/* ------------------------------------------------------------------ */

/*
 * The remote cursor is sent as its own update, not composited into the video,
 * so a client that ignores it shows nothing but the local arrow. That loses
 * every shape the desktop uses to say what a spot does -- resize handles at a
 * window edge, the text I-beam, the busy spinner -- while clicks still land
 * correctly, which makes it look like the window borders are dead.
 *
 * Cursors are converted to BGRA here and sent whole. They are small and change
 * rarely, so caching them by id would add bookkeeping for very little.
 */
#define MAX_CURSOR_EDGE 384u

static BOOL tx_pointer_send(rdpContext* context, const rdpPointer* pointer)
{
	termixContext* ctx = g_session;
	if (!ctx || !pointer)
		return TRUE;

	const UINT32 width = pointer->width;
	const UINT32 height = pointer->height;
	if (width == 0 || height == 0 || width > MAX_CURSOR_EDGE || height > MAX_CURSOR_EDGE)
		return TRUE;

	const size_t pixels = (size_t)width * height * 4u;
	BYTE* payload = (BYTE*)malloc(8 + pixels);
	if (!payload)
		return FALSE;

	put_u16(payload, (UINT16)width);
	put_u16(payload + 2, (UINT16)height);
	put_u16(payload + 4, (UINT16)pointer->xPos);
	put_u16(payload + 6, (UINT16)pointer->yPos);

	/* A cursor that cannot be converted is skipped rather than sent as noise:
	 * the previous one stays, which beats painting garbage over the pointer. */
	if (!freerdp_image_copy_from_pointer_data(
	        payload + 8, PIXEL_FORMAT_BGRA32, 0, 0, 0, width, height, pointer->xorMaskData,
	        pointer->lengthXorMask, pointer->andMaskData, pointer->lengthAndMask, pointer->xorBpp,
	        &context->gdi->palette))
	{
		free(payload);
		return TRUE;
	}

	if (ctx->cursorsSent++ == 0)
	{
		fprintf(stderr, "[%s] first cursor: %ux%u hotspot %u,%u\n", TAG, width, height,
		        pointer->xPos, pointer->yPos);
		fflush(stderr);
	}

	wire_send(ctx, "CURS", payload, (UINT32)(8 + pixels));
	free(payload);
	return TRUE;
}

static BOOL tx_Pointer_New(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(pointer);
	return TRUE;
}

static void tx_Pointer_Free(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(pointer);
}

static BOOL tx_Pointer_Set(rdpContext* context, rdpPointer* pointer)
{
	return tx_pointer_send(context, pointer);
}

/* Hiding the cursor is a shape like any other, so it travels as a zero-sized
 * one rather than needing its own frame type. */
static BOOL tx_Pointer_SetNull(rdpContext* context)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (ctx)
	{
		BYTE payload[8] = { 0 };
		wire_send(ctx, "CURS", payload, sizeof(payload));
	}
	return TRUE;
}

static BOOL tx_Pointer_SetDefault(rdpContext* context)
{
	WINPR_UNUSED(context);
	termixContext* ctx = g_session;
	if (ctx)
		wire_send(ctx, "CURD", NULL, 0);
	return TRUE;
}

/* The server also tells the client where to warp the cursor. Honouring that
 * would fight the physical mouse, so it is accepted and dropped -- the same
 * choice the browser forces on every web client. */
static BOOL tx_Pointer_SetPosition(rdpContext* context, UINT32 x, UINT32 y)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	return TRUE;
}

static void tx_register_pointer(rdpContext* context)
{
	rdpPointer pointer = { 0 };
	pointer.size = sizeof(rdpPointer);
	pointer.New = tx_Pointer_New;
	pointer.Free = tx_Pointer_Free;
	pointer.Set = tx_Pointer_Set;
	pointer.SetNull = tx_Pointer_SetNull;
	pointer.SetDefault = tx_Pointer_SetDefault;
	pointer.SetPosition = tx_Pointer_SetPosition;
	graphics_register_pointer(context->graphics, &pointer);
}

/* gdi_ResetGraphics calls update->DesktopResize unconditionally and asserts
 * that it is set (libfreerdp/gdi/gfx.c:121). Leaving it NULL aborts the whole
 * process from the channel thread on the server's first ResetGraphics PDU --
 * before a single surface is created -- which looks exactly like a server that
 * connects and then never sends graphics. It is the one update callback gfx.c
 * touches; the sample client registers the same handler.
 *
 * This owns the HELO for both resize paths: the gfx one above, and a
 * server-initiated deactivate/reactivate, which never reaches ResetGraphics. */
static BOOL tx_desktop_resize(rdpContext* context)
{
	termixContext* ctx = (termixContext*)context;
	rdpSettings* settings = context->settings;
	const UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	const UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

	ctx->desktopWidth = width;
	ctx->desktopHeight = height;

	BYTE payload[8];
	put_u32(payload, width);
	put_u32(payload + 4, height);
	pthread_mutex_lock(&ctx->paintLock);
	wire_send(ctx, "HELO", payload, sizeof(payload));
	shadow_reset(ctx, width, height);
	pthread_mutex_unlock(&ctx->paintLock);

	fprintf(stderr, "[%s] desktop resize %ux%u\n", TAG, width, height);
	fflush(stderr);

	return gdi_resize(context->gdi, width, height);
}

static BOOL tx_post_connect(freerdp* instance)
{
	termixContext* ctx = (termixContext*)instance->context;
	rdpSettings* settings = instance->context->settings;

	/* The core needs a GDI even though nothing here draws into it: without one
	 * the update path is unset and the transport read loop spins until it gives
	 * up with "BIO_read retries exceeded".
	 *
	 * DeactivateClientDecoding then stops the library allocating codecs and
	 * decoding anything, which is FreeRDP's own supported way to parse the
	 * protocol without processing graphics. The gdi does own the gfx channel
	 * and its surface bookkeeping, but DeactivateClientDecoding leaves its
	 * SurfaceCommand NULL, which is the slot the H.264 passes through
	 * untouched. This mirrors the sample client's post_connect. */
	if (!gdi_init(instance, PIXEL_FORMAT_XRGB32))
	{
		wire_error(ctx, "gdi_init failed");
		return FALSE;
	}
	/* The GDI decodes, but only what the passthrough will not carry. Leaving it
	 * active is what lets a default Windows host -- which draws in ClearCodec
	 * and progressive -- still produce a picture. tx_SurfaceCommand hands those
	 * to the GDI and reads the pixels back; H.264 never reaches it, so the
	 * frames that matter are still never decoded here. */
	if (!freerdp_settings_set_bool(settings, FreeRDP_DeactivateClientDecoding, FALSE))
		return FALSE;

	instance->context->update->DesktopResize = tx_desktop_resize;
	tx_register_pointer(instance->context);

	ctx->desktopWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	ctx->desktopHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

	BYTE payload[8];
	put_u32(payload, ctx->desktopWidth);
	put_u32(payload + 4, ctx->desktopHeight);
	pthread_mutex_lock(&ctx->paintLock);
	wire_send(ctx, "HELO", payload, sizeof(payload));
	shadow_reset(ctx, ctx->desktopWidth, ctx->desktopHeight);
	pthread_mutex_unlock(&ctx->paintLock);
	fprintf(stderr, "[%s] post_connect sent HELO %ux%u\n", TAG, ctx->desktopWidth,
	        ctx->desktopHeight);
	fflush(stderr);

	return TRUE;
}

static void tx_post_disconnect(freerdp* instance)
{
	if (!instance || !instance->context)
		return;

	termixContext* ctx = (termixContext*)instance->context;
	BYTE payload[4];
	put_u32(payload, 0);
	wire_send(ctx, "BYE ", payload, sizeof(payload));
}

/* ------------------------------------------------------------------ */
/* input                                                               */
/* ------------------------------------------------------------------ */



/*
 * Input that goes nowhere is silent by nature: a browser that never sends and a
 * FreeRDP that rejects what arrives look identical from the remote desktop. The
 * first event of each kind is logged with its values, and failures are counted,
 * so the two can be told apart without guessing.
 */
static void handle_input(termixContext* ctx, const char magic[4], const BYTE* payload, UINT32 length)
{
	rdpInput* input = ctx->context.input;
	if (!input)
		return;

	BOOL handled = TRUE;
	BOOL sent = TRUE;

	if (memcmp(magic, "KEYE", 4) == 0 && length >= 4)
	{
		const UINT16 flags = read_u16(payload);
		const UINT16 code = read_u16(payload + 2);
		if (ctx->keyEvents++ == 0)
		{
			fprintf(stderr, "[%s] first key event: flags=0x%04X code=0x%02X\n", TAG, flags, code);
			fflush(stderr);
		}
		sent = freerdp_input_send_keyboard_event(input, flags, code);
	}
	else if (memcmp(magic, "UNIC", 4) == 0 && length >= 4)
	{
		ctx->keyEvents++;
		sent = freerdp_input_send_unicode_keyboard_event(input, read_u16(payload),
		                                                 read_u16(payload + 2));
	}
	else if (memcmp(magic, "MOUS", 4) == 0 && length >= 6)
	{
		const UINT16 flags = read_u16(payload);
		const UINT16 x = read_u16(payload + 2);
		const UINT16 y = read_u16(payload + 4);
		if (ctx->pointerEvents++ == 0)
		{
			fprintf(stderr, "[%s] first pointer event: flags=0x%04X at %u,%u\n", TAG, flags, x, y);
			fflush(stderr);
		}
		sent = freerdp_input_send_mouse_event(input, flags, x, y);
	}
	else if (memcmp(magic, "EMOU", 4) == 0 && length >= 6)
	{
		ctx->pointerEvents++;
		sent = freerdp_input_send_extended_mouse_event(input, read_u16(payload),
		                                               read_u16(payload + 2), read_u16(payload + 4));
	}
	else if (memcmp(magic, "SIZE", 4) == 0 && length >= 4)
	{
		pthread_mutex_lock(&ctx->dispLock);
		ctx->wantedWidth = sanitize_dimension(read_u16(payload), 0);
		ctx->wantedHeight = sanitize_dimension(read_u16(payload + 2), 0);
		pthread_mutex_unlock(&ctx->dispLock);
		send_wanted_size(ctx);
	}
	else if (memcmp(magic, "NOAV", 4) == 0)
	{
		/* The browser cannot decode this stream. The GDI can -- it is already
		 * decoding every codec the passthrough does not carry -- so everything
		 * goes that way now. Slower and far more bandwidth, but a picture. */
		if (!ctx->serverDecode)
		{
			/* What it painted before is unknown, so start from nothing. */
			pthread_mutex_lock(&ctx->paintLock);
			ctx->serverDecode = TRUE;
			if (ctx->shadow)
				shadow_reset(ctx, ctx->shadowWidth, ctx->shadowHeight);
			pthread_mutex_unlock(&ctx->paintLock);
			fprintf(stderr, "[%s] browser cannot decode; decoding on this side\n", TAG);
			fflush(stderr);
		}
	}
	else if (memcmp(magic, "FACK", 4) == 0 && length >= 4)
	{
		/* The server's own frames are acknowledged by the library, so an
		 * answer to one of those is of no use here. One to a flush of this
		 * side says how far the browser has got. */
		const UINT32 frameId = read_u32(payload);
		note_painted(ctx, frameId);
		if (frameId & FLUSH_FRAME_BIT)
			__atomic_store_n(&ctx->flushAcked, frameId & ~FLUSH_FRAME_BIT, __ATOMIC_RELEASE);
	}
	else if (memcmp(magic, "FOFR", 4) == 0)
		offer_files(ctx, payload, length);
	else if (memcmp(magic, "IOFR", 4) == 0)
		offer_image(ctx);
	else if (memcmp(magic, "IDAT", 4) == 0)
		answer_server_image(ctx, payload, length);
	else if (memcmp(magic, "FDAT", 4) == 0 && length >= 5)
		answer_server_piece(ctx, read_u32(payload), payload[4] != 0, payload + 5, length - 5);
	else if (memcmp(magic, "FGET", 4) == 0 && length >= 24)
		request_remote_piece(ctx, payload);
	else if (memcmp(magic, "FREL", 4) == 0 && length >= 4)
		release_remote_files(ctx, read_u32(payload));
	else if (memcmp(magic, "CLIP", 4) == 0)
	{
		/* Held, not pushed: the server pulls the bytes only if something
		 * pastes, so all that goes out now is the announcement. */
		if (length <= MAX_CLIPBOARD_BYTES)
		{
			char* copy = (char*)malloc((size_t)length + 1);
			if (copy)
			{
				memcpy(copy, payload, length);
				copy[length] = '\0';

				pthread_mutex_lock(&ctx->clipboardLock);
				free(ctx->outgoingClipboard);
				ctx->outgoingClipboard = copy;
				/* The newer copy wins. What the server is still pasting is
				 * pinned, and the browser keeps those files. */
				free(ctx->offeredFiles);
				ctx->offeredFiles = NULL;
				ctx->offeredImage = FALSE;
				pthread_mutex_unlock(&ctx->clipboardLock);

				tx_cliprdr_send_format_list(ctx);
			}
		}
	}
	else
		handled = FALSE;

	if (handled && !sent && ctx->inputRejected++ == 0)
	{
		fprintf(stderr, "[%s] FreeRDP rejected an input event (%.4s)\n", TAG, magic);
		fflush(stderr);
	}
}

static void* input_thread(void* arg)
{
	termixContext* ctx = (termixContext*)arg;
	BYTE header[8];

	for (;;)
	{
		size_t got = 0;
		while (got < sizeof(header))
		{
			const ssize_t n = recv(ctx->sock, header + got, sizeof(header) - got, 0);
			if (n <= 0)
				goto done;
			got += (size_t)n;
		}

		const UINT32 length = read_u32(header + 4);
		if (length > MAX_FRAME_PAYLOAD)
			goto done;

		BYTE* payload = length ? (BYTE*)malloc(length) : NULL;
		if (length && !payload)
			goto done;

		got = 0;
		while (got < length)
		{
			const ssize_t n = recv(ctx->sock, payload + got, length - got, 0);
			if (n <= 0)
			{
				free(payload);
				goto done;
			}
			got += (size_t)n;
		}

		handle_input(ctx, (const char*)header, payload, length);
		free(payload);
	}

done:
	freerdp_abort_connect_context(&ctx->context);
	return NULL;
}

/* ------------------------------------------------------------------ */
/* client boilerplate                                                  */
/* ------------------------------------------------------------------ */

/* Text from outside this process, made safe to stand inside a JSON string. */
static void json_escape(const char* text, char* out, size_t room)
{
	size_t used = 0;
	for (const BYTE* c = (const BYTE*)(text ? text : ""); *c && used + 7 < room; c++)
	{
		if (*c == '"' || *c == '\\')
		{
			out[used++] = '\\';
			out[used++] = (char)*c;
		}
		else if (*c < 0x20)
			used += (size_t)snprintf(out + used, room - used, "\\u%04x", *c);
		else
			out[used++] = (char)*c;
	}
	out[used] = '\0';
}

/*
 * The host's certificate, checked against the one seen before.
 *
 * Windows signs its own, so there is no authority to ask: what can be known is
 * whether it is still the same machine. The first one is taken and reported,
 * and Termix remembers it; after that a different one ends the connection
 * here, which is before any password has been sent.
 */
static int tx_verify_certificate(freerdp* instance, const BYTE* data, size_t length,
                                 const char* hostname, UINT16 port, DWORD flags)
{
	termixContext* ctx = (termixContext*)instance->context;
	WINPR_UNUSED(hostname);
	WINPR_UNUSED(port);
	WINPR_UNUSED(flags);

	char* pem = (char*)calloc(1, length + 1);
	if (!pem)
		return 0;
	memcpy(pem, data, length);
	rdpCertificate* certificate = freerdp_certificate_new_from_pem(pem);
	free(pem);
	if (!certificate)
		return 0;

	char* fingerprint = freerdp_certificate_get_fingerprint_by_hash_ex(certificate, "sha256", FALSE);
	char* subject = freerdp_certificate_get_subject(certificate);
	char* issuer = freerdp_certificate_get_issuer(certificate);
	freerdp_certificate_free(certificate);
	const BOOL accepted =
	    fingerprint && strlen(fingerprint) == 64 &&
	    (!ctx->certExpected[0] || _stricmp(fingerprint, ctx->certExpected) == 0);

	char safeSubject[600];
	char safeIssuer[600];
	json_escape(subject, safeSubject, sizeof(safeSubject));
	json_escape(issuer, safeIssuer, sizeof(safeIssuer));
	char report[1600];
	const int size = snprintf(report, sizeof(report),
	                          "{\"fingerprint\":\"%s\",\"expected\":\"%s\",\"accepted\":%s,"
	                          "\"subject\":\"%s\",\"issuer\":\"%s\"}",
	                          fingerprint ? fingerprint : "", ctx->certExpected,
	                          accepted ? "true" : "false", safeSubject, safeIssuer);
	if (size > 0 && (size_t)size < sizeof(report))
		wire_send(ctx, "CERT", report, (UINT32)size);
	fprintf(stderr, "[%s] certificate %s (%s)\n", TAG, fingerprint ? fingerprint : "unreadable",
	        accepted ? (ctx->certExpected[0] ? "as expected" : "first seen") : "CHANGED, refused");
	fflush(stderr);

	free(fingerprint);
	free(subject);
	free(issuer);
	ctx->certRefused = !accepted;
	return accepted ? 1 : 0;
}

static BOOL tx_client_new(freerdp* instance, rdpContext* context)
{
	termixContext* ctx = (termixContext*)context;
	instance->PreConnect = tx_pre_connect;
	instance->PostConnect = tx_post_connect;
	instance->PostDisconnect = tx_post_disconnect;
	instance->VerifyX509Certificate = tx_verify_certificate;
	pthread_mutex_init(&ctx->writeLock, NULL);
	pthread_mutex_init(&ctx->clipboardLock, NULL);
	pthread_mutex_init(&ctx->paintLock, NULL);
	pthread_mutex_init(&ctx->marksLock, NULL);
	pthread_mutex_init(&ctx->dispLock, NULL);
	return TRUE;
}

static void tx_client_free(freerdp* instance, rdpContext* context)
{
	if (!context)
		return;
	termixContext* ctx = (termixContext*)context;
	pthread_mutex_destroy(&ctx->writeLock);
	pthread_mutex_destroy(&ctx->clipboardLock);
	pthread_mutex_destroy(&ctx->paintLock);
	pthread_mutex_destroy(&ctx->marksLock);
	pthread_mutex_destroy(&ctx->dispLock);
	free(ctx->shadow);
	free(ctx->scratch);
	free(ctx->offeredFiles);
	free(ctx->outgoingClipboard);
}

static int tx_client_start(rdpContext* context)
{
	return 0;
}

static int tx_client_stop(rdpContext* context)
{
	return 0;
}

static int RdpClientEntry(RDP_CLIENT_ENTRY_POINTS* pEntryPoints)
{
	ZeroMemory(pEntryPoints, sizeof(RDP_CLIENT_ENTRY_POINTS));
	pEntryPoints->Version = RDP_CLIENT_INTERFACE_VERSION;
	pEntryPoints->Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	pEntryPoints->ContextSize = sizeof(termixContext);
	pEntryPoints->ClientNew = tx_client_new;
	pEntryPoints->ClientFree = tx_client_free;
	pEntryPoints->ClientStart = tx_client_start;
	pEntryPoints->ClientStop = tx_client_stop;
	return 0;
}

/* ------------------------------------------------------------------ */
/* session                                                             */
/* ------------------------------------------------------------------ */

/* Minimal JSON string/number extraction. The only producer of this message is
 * Termix's own backend, so a full parser would be weight without a purpose. */
static BOOL json_string(const char* json, const char* key, char* out, size_t outLen)
{
	char pattern[64];
	(void)snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	const char* at = strstr(json, pattern);
	if (!at)
		return FALSE;
	at = strchr(at + strlen(pattern), ':');
	if (!at)
		return FALSE;
	at = strchr(at, '"');
	if (!at)
		return FALSE;
	at++;
	size_t i = 0;
	while (*at && *at != '"' && i + 1 < outLen)
		out[i++] = *at++;
	out[i] = '\0';
	return TRUE;
}

static UINT32 json_number(const char* json, const char* key, UINT32 fallback)
{
	char pattern[64];
	(void)snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	const char* at = strstr(json, pattern);
	if (!at)
		return fallback;
	at = strchr(at + strlen(pattern), ':');
	if (!at)
		return fallback;
	return (UINT32)strtoul(at + 1, NULL, 10);
}

static BOOL json_bool(const char* json, const char* key, BOOL fallback)
{
	char pattern[64];
	(void)snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	const char* at = strstr(json, pattern);
	if (!at)
		return fallback;
	at = strchr(at + strlen(pattern), ':');
	if (!at)
		return fallback;
	while (*at == ':' || *at == ' ')
		at++;
	return strncmp(at, "true", 4) == 0;
}

/*
 * Whether trying again could help.
 *
 * Only a connection that broke, or a host that cannot be reached at the
 * moment. Never a refusal: repeating a wrong password locks the account, and
 * coming back after someone else took the session over would take it from
 * them, and they from us, for ever.
 */
static BOOL worth_retrying(rdpContext* context, BOOL wasConnected)
{
	termixContext* ctx = (termixContext*)context;
	if (ctx->certRefused)
		return FALSE;

	if (wasConnected)
	{
		/* What the server gave as its reason, when it gave one. */
		const UINT32 info = freerdp_error_info(context->instance);
		return info == ERRINFO_SUCCESS || info == ERRINFO_NONE;
	}

	switch (freerdp_get_last_error(context))
	{
		case FREERDP_ERROR_CONNECT_FAILED:
		case FREERDP_ERROR_CONNECT_TRANSPORT_FAILED:
		case FREERDP_ERROR_DNS_ERROR:
		case FREERDP_ERROR_DNS_NAME_NOT_FOUND:
			return TRUE;
		default:
			return FALSE;
	}
}

static int run_session(int sock, const char* json)
{
	RDP_CLIENT_ENTRY_POINTS entry = { 0 };
	RdpClientEntry(&entry);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context)
		return 1;

	termixContext* ctx = (termixContext*)context;
	ctx->sock = sock;
	g_session = ctx;

	/* Regions are lossless unless told otherwise. The measured alternative is
	 * 24x smaller and blurs text, which is the wrong default for a desktop but
	 * the right one for a link that cannot carry the lossless rate. */
	const char* losslessEnv = getenv("BRIDGE_RECT_LOSSLESS");
	if (losslessEnv && losslessEnv[0] == '1')
	{
		ctx->losslessOnly = TRUE;
		fprintf(stderr, "[%s] every region kept lossless\n", TAG);
		fflush(stderr);
	}

	const char* flushEnv = getenv("BRIDGE_FLUSH_MS");
	if (flushEnv && *flushEnv)
	{
		const long parsed = strtol(flushEnv, NULL, 10);
		if (parsed > 0 && parsed <= 1000)
			ctx->flushMs = (UINT32)parsed;
		fprintf(stderr, "[%s] large updates at most every %u ms\n", TAG,
		        ctx->flushMs ? ctx->flushMs : FALLBACK_FLUSH_MS);
		fflush(stderr);
	}

	const char* qualityEnv = getenv("BRIDGE_RECT_QUALITY");
	if (qualityEnv && *qualityEnv)
	{
		const long parsed = strtol(qualityEnv, NULL, 10);
		if (parsed > 0 && parsed <= 100)
		{
			ctx->rectQuality = (UINT32)parsed;
			fprintf(stderr,
			        "[%s] regions encoded lossy at quality %u -- smaller, and text will show it\n",
			        TAG, ctx->rectQuality);
		}
		else
			fprintf(stderr,
			        "[%s] BRIDGE_RECT_QUALITY='%s' out of range (1-100), staying lossless\n", TAG,
			        qualityEnv);
		fflush(stderr);
	}

	rdpSettings* settings = context->settings;
	char buffer[512];

	if (json_string(json, "host", buffer, sizeof(buffer)))
		freerdp_settings_set_string(settings, FreeRDP_ServerHostname, buffer);
	if (json_string(json, "username", buffer, sizeof(buffer)))
		freerdp_settings_set_string(settings, FreeRDP_Username, buffer);
	if (json_string(json, "password", buffer, sizeof(buffer)))
		freerdp_settings_set_string(settings, FreeRDP_Password, buffer);
	if (json_string(json, "domain", buffer, sizeof(buffer)))
		freerdp_settings_set_string(settings, FreeRDP_Domain, buffer);

	freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, json_number(json, "port", 3389));
	freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth,
	                            sanitize_dimension(json_number(json, "width", 1920), 1920));
	freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight,
	                            sanitize_dimension(json_number(json, "height", 1080), 1080));

	json_string(json, "certFingerprint", ctx->certExpected, sizeof(ctx->certExpected));

	/* Which host wants a printer is a property of the host, not of the
	 * container. BRIDGE_PRINTER is still honoured as a deployment-wide
	 * override, because a bridge that has to be taken out of the printing
	 * business should not require every host to be edited. */
	ctx->wantPrinter = json_bool(json, "printer", FALSE);
	/* A browser that does not know CPYR would skip it and be wrong for good. */
	ctx->copyRects = json_bool(json, "copyRects", FALSE);
	/* Announced only for a browser that can answer: a paste would wait. */
	ctx->wantFiles = json_bool(json, "fileClipboard", FALSE);
	ctx->wantImages = json_bool(json, "imageClipboard", FALSE);
	freerdp_settings_set_bool(settings, FreeRDP_ExternalCertificateManagement, TRUE);

	fprintf(stderr, "[%s] connecting to %s:%u as '%s' domain '%s' %ux%u\n", TAG,
	        freerdp_settings_get_string(settings, FreeRDP_ServerHostname),
	        freerdp_settings_get_uint32(settings, FreeRDP_ServerPort),
	        freerdp_settings_get_string(settings, FreeRDP_Username),
	        freerdp_settings_get_string(settings, FreeRDP_Domain),
	        freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	        freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
	fflush(stderr);

	pthread_t reader;
	pthread_create(&reader, NULL, input_thread, ctx);
	pthread_detach(reader);

	int rc = 0;
	if (!freerdp_connect(context->instance))
	{
		/* "connect failed" on its own is unactionable: the reason is the whole
		 * diagnosis, so report FreeRDP's own error name and text. */
		const UINT32 code = freerdp_get_last_error(context);
		char message[512];
		(void)snprintf(message, sizeof(message), "freerdp_connect failed: %s (%s, 0x%08X)",
		               freerdp_get_last_error_string(code), freerdp_get_last_error_name(code),
		               code);
		fprintf(stderr, "[%s] %s\n", TAG, message);
		fflush(stderr);
		if (worth_retrying(context, FALSE))
			wire_send(ctx, "LOST", NULL, 0);
		wire_error(ctx, message);
		rc = 1;
		goto cleanup;
	}

	fprintf(stderr, "[%s] connected to %s\n", TAG,
	        freerdp_settings_get_string(settings, FreeRDP_ServerHostname));
	fflush(stderr);

	/* Why the loop ends is the whole diagnosis when a session drops right after
	 * connecting, so each exit path says which one it was. */
	const char* reason = "unknown";
	UINT32 idleSeconds = 0;
	UINT64 statsTick = GetTickCount64();
	const UINT64 startTick = statsTick;
	UINT32 statsFrames = 0;
	UINT32 statsUpdates = 0;
	BOOL warnedNoH264 = FALSE;
	for (;;)
	{
		/* A busy session never goes idle, so the frame rate has to be reported
		 * on a clock rather than off the idle branch -- and the frame rate is
		 * the number this whole path exists to move. */
		const UINT64 now = GetTickCount64();
		if (now - statsTick >= 5000)
		{
			const UINT32 delta = ctx->frameCount - statsFrames;
			const UINT32 updates = ctx->updatesSeen - statsUpdates;
			fprintf(stderr,
			        "[%s] %.1f fps (%u frames in %llums); %.1f updates/s without H.264, "
			        "longest gap while moving %llums\n",
			        TAG, (double)delta * 1000.0 / (double)(now - statsTick), delta,
			        (unsigned long long)(now - statsTick),
			        (double)updates * 1000.0 / (double)(now - statsTick),
			        (unsigned long long)ctx->longestGap);
			statsUpdates = ctx->updatesSeen;
			ctx->longestGap = 0;

			/* The other end of the same frames: how many the browser showed,
			 * how long after they left here, and the longest it stood still. */
			pthread_mutex_lock(&ctx->marksLock);
			if (ctx->framesPainted)
				fprintf(stderr,
				        "[%s] browser painted %.1f frames/s, %.0fms after sending (max %llums), "
				        "longest gap while moving %llums\n",
				        TAG, (double)ctx->framesPainted * 1000.0 / (double)(now - statsTick),
				        (double)ctx->paintDelaySum / ctx->framesPainted,
				        (unsigned long long)ctx->paintDelayMax,
				        (unsigned long long)ctx->longestPaintGap);
			ctx->framesPainted = 0;
			ctx->paintDelaySum = ctx->paintDelayMax = ctx->longestPaintGap = 0;
			pthread_mutex_unlock(&ctx->marksLock);
			fflush(stderr);
			log_codec_mix(ctx);
			statsTick = now;
			statsFrames = ctx->frameCount;

			/* A server that draws in ClearCodec or progressive leaves this path
			 * with nothing to carry, and the viewer sees a black screen with no
			 * hint why -- the session is otherwise healthy, so nothing else
			 * fails. Windows only offers H.264 once the "Prioritize H.264/AVC
			 * 444" policy is on, which is a target-side setting no amount of
			 * client code can substitute for. Say so once, rather than leaving
			 * a working connection that shows nothing. */
			/* Only once the session has had time to show its hand. A host
			 * that mixes codecs draws in ClearCodec for many seconds before
			 * the first H.264 frame, and warning at five would be wrong about
			 * a session that is about to be fine. */
			if (!warnedNoH264 && ctx->frameCount == 0 && now - startTick >= 15000)
			{
				UINT32 otherCodecs = 0;
				for (UINT16 id = 0; id < ARRAYSIZE(ctx->codecCounts); id++)
					otherCodecs += ctx->codecCounts[id];

				if (otherCodecs > 0)
				{
					warnedNoH264 = TRUE;
					/* A notice, not an error: the fallback path is drawing, so
					 * the session works. It is just the expensive way to do it,
					 * and the remedy is one policy on the target. */
					wire_send(ctx, "WARN", "no-h264", 7);
					fprintf(stderr,
					        "[%s] no H.264 after %u surface commands, falling back to decoded "
					        "rects -- enable the 'Prioritize H.264/AVC 444 graphics mode' "
					        "policy on the target for the fast path\n",
					        TAG, otherCodecs);
					fflush(stderr);
				}
			}
		}

		HANDLE handles[64];
		const DWORD count =
		    freerdp_get_event_handles(context, handles, ARRAYSIZE(handles));
		if (count == 0)
		{
			reason = "freerdp_get_event_handles returned no handles";
			break;
		}

		/* A repaint that nothing follows must not sit in the pending region
		 * until the next one. While something is owed the loop wakes on the
		 * flush interval instead of the idle one. */
		RdpgfxClientContext* gfx = ctx->gfx;
		paint_lock(ctx, gfx);
		flush_pending_regions(ctx, gfx, FALSE);
		const DWORD timeout = has_pending_regions(ctx) ? flush_interval(ctx) : 1000;
		paint_unlock(ctx, gfx);
		const DWORD wait = WaitForMultipleObjects(count, handles, FALSE, timeout);
		if (wait == WAIT_FAILED)
		{
			reason = "WaitForMultipleObjects failed";
			break;
		}

		if (wait == WAIT_TIMEOUT)
		{
			/* Nothing happened this second. Say so periodically: silence here
			 * is itself the symptom when a server accepts the session and then
			 * never sends a frame. The short wake does not count as a second. */
			if (timeout == 1000 && ++idleSeconds % 5 == 0)
			{
				fprintf(stderr, "[%s] idle %us, frames=%u\n", TAG, idleSeconds,
				        ctx->frameCount);
				fflush(stderr);
			}
			if (freerdp_shall_disconnect_context(context))
			{
				reason = "server requested disconnect";
				break;
			}
			continue;
		}
		idleSeconds = 0;

		if (!freerdp_check_event_handles(context))
		{
			const UINT32 code = freerdp_get_last_error(context);
			static char detail[256];
			(void)snprintf(detail, sizeof(detail), "check_event_handles failed: %s (%s, 0x%08X)",
			               freerdp_get_last_error_string(code),
			               freerdp_get_last_error_name(code), code);
			reason = detail;
			break;
		}

		if (freerdp_shall_disconnect_context(context))
		{
			reason = "server requested disconnect";
			break;
		}
	}

	const BOOL lost = worth_retrying(context, TRUE);
	fprintf(stderr, "[%s] session loop ended: %s (server said 0x%08X%s)\n", TAG, reason,
	        freerdp_error_info(context->instance), lost ? ", worth retrying" : "");
	fflush(stderr);
	if (lost)
		wire_send(ctx, "LOST", NULL, 0);
	wire_error(ctx, reason);

	freerdp_disconnect(context->instance);

cleanup:
	freerdp_client_context_free(context);
	return rc;
}

/* ------------------------------------------------------------------ */
/* listener                                                            */
/* ------------------------------------------------------------------ */

static BOOL read_exact(int fd, void* buf, size_t len)
{
	BYTE* p = (BYTE*)buf;
	size_t got = 0;
	while (got < len)
	{
		const ssize_t n = recv(fd, p + got, len - got, 0);
		if (n <= 0)
			return FALSE;
		got += (size_t)n;
	}
	return TRUE;
}

static void handle_client(int sock)
{
	BYTE header[8];
	if (!read_exact(sock, header, sizeof(header)))
		return;
	if (memcmp(header, "CONN", 4) != 0)
		return;

	const UINT32 length = read_u32(header + 4);
	if (length == 0 || length > 64 * 1024)
		return;

	char* json = (char*)calloc(1, length + 1);
	if (!json)
		return;
	if (!read_exact(sock, json, length))
	{
		free(json);
		return;
	}

	const int flag = 1;
	setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

	run_session(sock, json);
	free(json);
}

int main(int argc, char* argv[])
{
	const char* portEnv = getenv("BRIDGE_PORT");
	const int port = portEnv ? atoi(portEnv) : DEFAULT_PORT;

	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);

	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0)
	{
		perror("socket");
		return 1;
	}

	const int reuse = 1;
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	struct sockaddr_in addr = { 0 };
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);

	if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) < 0)
	{
		perror("bind");
		return 1;
	}
	if (listen(listener, 16) < 0)
	{
		perror("listen");
		return 1;
	}

	fprintf(stderr, "[%s] listening on %d\n", TAG, port);
	fflush(stderr);

	for (;;)
	{
		const int sock = accept(listener, NULL, NULL);
		if (sock < 0)
		{
			if (errno == EINTR)
				continue;
			break;
		}

		/* One process per session: a FreeRDP crash loses that session only. */
		const pid_t pid = fork();
		if (pid == 0)
		{
			close(listener);
			handle_client(sock);
			close(sock);
			_exit(0);
		}
		close(sock);
	}

	close(listener);
	return 0;
}
