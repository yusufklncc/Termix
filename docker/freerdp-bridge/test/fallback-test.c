/*
 * Drives the bridge's path for hosts without H.264 and checks the result.
 *
 * It includes bridge.c itself, stands in for the server by drawing on a GDI
 * surface through the same callbacks FreeRDP uses, and for the browser by
 * rebuilding a canvas from what comes out of the socket. Every scene ends with
 * the two compared pixel by pixel: a saving that leaves something stale on
 * screen is a failure, not a saving.
 *
 *   fallback-test [--slow-link KBPS]
 *
 * Also compiles against a bridge.c from before CPYR (-DOLD_BRIDGE), which is
 * how the two are measured against each other.
 */
#define _GNU_SOURCE
#define main bridge_main
#include BRIDGE_SOURCE
#undef main

#include <webp/decode.h>

#define W 1920u
#define H 1080u

static gdiGfxSurface surface;
static RdpgfxClientContext gfx;
static BYTE* canvas; /* RGBA, what a browser would show */
static int failures = 0;
static int slowKbps = 0;
static UINT64 received = 0;
static UINT32 pictures = 0, copies = 0;
static pthread_mutex_t canvasLock = PTHREAD_MUTEX_INITIALIZER;
static int peer;
static volatile UINT64 lastFrameMs = 0;
/* A frame the test sends behind everything else, to know the rest arrived. */
#define FENCE 0x40000000u
static volatile UINT32 fenceSeen = 0;
/* Regions and copies with no frame end behind them, which a browser holds. */
static volatile UINT32 unshown = 0;
/* Frames ended with a copy and nothing painted after it. Every copy here
 * uncovers something, so each is a window shown moved with its old edge. */
static BOOL copyAlone = FALSE;
static volatile UINT32 bareCopies = 0;
/* Frames that changed the canvas, and the longest it stood still. */
static volatile UINT32 shown = 0;
static double shownAt = 0, longestStill = 0;
static double nowMs(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

/* ---- the browser ---- */

/*
 * What sits between the bridge and a browser: Termix takes everything at once
 * and holds what the link has not carried yet. So a slow link never blocks the
 * bridge; all it sees is that the answers come late.
 */
static BYTE* held = NULL;
static size_t heldSize = 0, heldAt = 0, heldRoom = 0;
static BOOL heldEnd = FALSE;
static pthread_mutex_t heldLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t heldMore = PTHREAD_COND_INITIALIZER;

static void* relay(void* arg)
{
	(void)arg;
	static BYTE chunk[256 * 1024];
	for (;;)
	{
		const ssize_t n = recv(peer, chunk, sizeof(chunk), 0);
		pthread_mutex_lock(&heldLock);
		if (n <= 0)
			heldEnd = TRUE;
		else
		{
			if (heldAt == heldSize)
				heldAt = heldSize = 0;
			if (heldSize + (size_t)n > heldRoom)
			{
				heldRoom = (heldSize + (size_t)n) * 2;
				held = realloc(held, heldRoom);
			}
			memcpy(held + heldSize, chunk, (size_t)n);
			heldSize += (size_t)n;
		}
		pthread_cond_signal(&heldMore);
		pthread_mutex_unlock(&heldLock);
		if (n <= 0)
			return NULL;
	}
}

static BOOL take(void* buffer, size_t length)
{
	BYTE* p = buffer;
	static double due = 0; /* when the link is free again */
	while (length)
	{
		pthread_mutex_lock(&heldLock);
		while (heldAt == heldSize && !heldEnd)
			pthread_cond_wait(&heldMore, &heldLock);
		size_t n = heldSize - heldAt;
		if (!n)
		{
			pthread_mutex_unlock(&heldLock);
			return FALSE;
		}
		if (n > length)
			n = length;
		if (slowKbps && n > 4096)
			n = 4096;
		memcpy(p, held + heldAt, n);
		heldAt += n;
		pthread_mutex_unlock(&heldLock);
		p += n;
		length -= n;
		if (slowKbps)
		{
			struct timespec t;
			clock_gettime(CLOCK_MONOTONIC, &t);
			const double now = (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
			due = (due > now ? due : now) + (double)n * 8.0 / slowKbps;
			if (due - now > 1.0)
				usleep((useconds_t)((due - now) * 1000.0));
		}
	}
	return TRUE;
}

static void* browser(void* arg)
{
	(void)arg;
	BYTE header[8];
	while (take(header, 8))
	{
		const UINT32 length = read_u32(header + 4);
		BYTE* payload = malloc(length ? length : 1);
		if (!take(payload, length))
			break;
		pthread_mutex_lock(&canvasLock);
		received += 8u + length;
		if (!memcmp(header, "RECT", 4) || !memcmp(header, "RECW", 4))
		{
			const UINT32 x = read_u16(payload + 2), y = read_u16(payload + 4);
			const UINT32 w = read_u16(payload + 6), h = read_u16(payload + 8);
			int dw = (int)w, dh = (int)h;
			BYTE* pixels = header[3] == 'T' ? payload + 10
			                                : WebPDecodeRGBA(payload + 10, length - 10, &dw, &dh);
			if (!pixels || dw != (int)w || dh != (int)h || x + w > W || y + h > H)
			{
				printf("FAIL bad region %u,%u %ux%u\n", x, y, w, h);
				failures++;
			}
			else
				for (UINT32 r = 0; r < h; r++)
					memcpy(canvas + ((y + r) * W + x) * 4u, pixels + (size_t)r * w * 4u, w * 4u);
			if (header[3] != 'T')
				WebPFree(pixels);
			pictures++;
			unshown++;
			copyAlone = FALSE;
			lastFrameMs = GetTickCount64();
		}
		else if (!memcmp(header, "CPYR", 4))
		{
			const UINT32 sx = read_u16(payload), sy = read_u16(payload + 2);
			const UINT32 w = read_u16(payload + 4), h = read_u16(payload + 6);
			const UINT32 dx = read_u16(payload + 8), dy = read_u16(payload + 10);
			BYTE* moved = malloc((size_t)w * h * 4u);
			for (UINT32 r = 0; r < h; r++)
				memcpy(moved + (size_t)r * w * 4u, canvas + ((sy + r) * W + sx) * 4u, w * 4u);
			for (UINT32 r = 0; r < h; r++)
				memcpy(canvas + ((dy + r) * W + dx) * 4u, moved + (size_t)r * w * 4u, w * 4u);
			free(moved);
			copies++;
			unshown++;
			copyAlone = TRUE;
		}
		else if (!memcmp(header, "FEND", 4))
		{
			if (copyAlone)
				bareCopies++;
			copyAlone = FALSE;
			if (unshown)
			{
				const double at = nowMs();
				if (shownAt && at - shownAt > longestStill)
					longestStill = at - shownAt;
				shownAt = at;
				shown++;
			}
			unshown = 0;
		}
		pthread_mutex_unlock(&canvasLock);
		if (!memcmp(header, "FEND", 4) && (read_u32(payload) & FENCE))
			fenceSeen = read_u32(payload);
		else if (!memcmp(header, "FEND", 4))
			handle_input(g_session, "FACK", payload, 4);
		free(payload);
	}
	return NULL;
}

/* ---- the server ---- */

static UINT get_ids(RdpgfxClientContext* c, UINT16** ids, UINT16* count)
{
	(void)c;
	*ids = calloc(1, sizeof(UINT16));
	(*ids)[0] = 1;
	*count = 1;
	return CHANNEL_RC_OK;
}
static void* get_data(RdpgfxClientContext* c, UINT16 id)
{
	(void)c;
	return id == 1 ? &surface : NULL;
}
static UINT update(RdpgfxClientContext* c)
{
	(void)c;
	region16_clear(&surface.invalidRegion);
	return CHANNEL_RC_OK;
}
static UINT gdi_end(RdpgfxClientContext* c, const RDPGFX_END_FRAME_PDU* p)
{
	(void)p;
	return c->UpdateSurfaces(c);
}
static void dirty(UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
	const RECTANGLE_16 r = { (UINT16)x, (UINT16)y, (UINT16)(x + w), (UINT16)(y + h) };
	region16_union_rect(&surface.invalidRegion, &surface.invalidRegion, &r);
}
/* What the next ClearCodec command holds. */
static const UINT32* source;
static UINT gdi_command(RdpgfxClientContext* c, const RDPGFX_SURFACE_COMMAND* cmd)
{
	(void)c;
	for (UINT32 y = 0; y < cmd->height; y++)
		memcpy(surface.data + ((cmd->top + y) * (size_t)surface.scanline) + cmd->left * 4u,
		       source + (size_t)(cmd->top + y) * W + cmd->left, cmd->width * 4u);
	dirty(cmd->left, cmd->top, cmd->width, cmd->height);
	return CHANNEL_RC_OK;
}
static UINT gdi_copy(RdpgfxClientContext* c, const RDPGFX_SURFACE_TO_SURFACE_PDU* p)
{
	(void)c;
	const UINT32 w = p->rectSrc.right - p->rectSrc.left, h = p->rectSrc.bottom - p->rectSrc.top;
	for (UINT32 n = 0; n < h; n++)
	{
		const UINT32 r = p->destPts[0].y > p->rectSrc.top ? h - 1 - n : n;
		memmove(surface.data + (p->destPts[0].y + r) * (size_t)surface.scanline + p->destPts[0].x * 4u,
		        surface.data + (p->rectSrc.top + r) * (size_t)surface.scanline + p->rectSrc.left * 4u,
		        w * 4u);
	}
	dirty(p->destPts[0].x, p->destPts[0].y, w, h);
	return CHANNEL_RC_OK;
}
/* Time spent inside the bridge, which is what limits how often it can paint:
 * preparing the scenes is the test's own cost. */
static double inBridge, longest;
static UINT32 updates;
static void draw(const UINT32* from, UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
	RDPGFX_SURFACE_COMMAND cmd = { 0 };
	cmd.surfaceId = 1;
	cmd.codecId = RDPGFX_CODECID_CLEARCODEC;
	cmd.left = x;
	cmd.top = y;
	cmd.right = x + w;
	cmd.bottom = y + h;
	cmd.width = w;
	cmd.height = h;
	source = from;
	const double at = nowMs();
	tx_SurfaceCommand(&gfx, &cmd);
	inBridge += nowMs() - at;
}
static void move(UINT32 x, UINT32 y, UINT32 w, UINT32 h, UINT32 dx, UINT32 dy)
{
	RDPGFX_POINT16 to = { (UINT16)dx, (UINT16)dy };
	RDPGFX_SURFACE_TO_SURFACE_PDU p = { 0 };
	p.surfaceIdSrc = p.surfaceIdDest = 1;
	p.rectSrc = (RECTANGLE_16){ (UINT16)x, (UINT16)y, (UINT16)(x + w), (UINT16)(y + h) };
	p.destPtsCount = 1;
	p.destPts = &to;
#ifdef OLD_BRIDGE
	gdi_copy(&gfx, &p);
#else
	tx_SurfaceToSurface(&gfx, &p);
#endif
}
static void end_frame(void)
{
	static UINT32 id = 0;
	RDPGFX_END_FRAME_PDU p = { ++id };
	tx_EndFrame(&gfx, &p);
}
/* What the session loop does while the server is quiet. */
static void turn(void)
{
#ifdef OLD_BRIDGE
	flush_pending_regions(g_session, &gfx);
#else
	paint_lock(g_session, &gfx);
	flush_pending_regions(g_session, &gfx, FALSE);
	paint_unlock(g_session, &gfx);
#endif
}

/* ---- scenes ---- */

static void timed_end_frame(void)
{
	const double at = nowMs();
	end_frame();
	const double took = nowMs() - at;
	inBridge += took;
	longest = took > longest ? took : longest;
	updates++;
}

static UINT32 noise(UINT32 v)
{
	v ^= v << 13;
	v ^= v >> 17;
	return v ^ (v << 5);
}
/* Rows of something text-like: a console, a list, a log. */
static UINT32* page(UINT32 scroll)
{
	UINT32* p = malloc((size_t)W * H * 4u);
	for (UINT32 y = 0; y < H; y++)
	{
		const UINT32 line = (y + scroll) / 18u, in = (y + scroll) % 18u;
		for (UINT32 x = 0; x < W; x++)
		{
			UINT32 c = line % 2 ? 0xFFF7F7F7 : 0xFFFFFFFF;
			const UINT32 glyph = noise((line + 1) * 7919u + x / 9u * 104729u);
			if (in > 3 && in < 14 && glyph % 5 && x / 9u < 20 + noise(line + 3) % 160)
			{
				const UINT32 bit = noise(glyph + in * 31u + x % 9u);
				c = bit % 4 == 0 ? 0xFF202020 : bit % 4 == 1 ? 0xFF8A8A8A : c;
			}
			p[(size_t)y * W + x] = c;
		}
	}
	return p;
}

static UINT64 bytesAt;
static UINT32 picturesAt, copiesAt;
static UINT64 startAt;

static void begin(void)
{
	pthread_mutex_lock(&canvasLock);
	bytesAt = received;
	picturesAt = pictures;
	copiesAt = copies;
	pthread_mutex_unlock(&canvasLock);
	startAt = GetTickCount64();
	inBridge = longest = 0;
	updates = 0;
	shown = 0;
	shownAt = longestStill = 0;
}
static void pace(UINT32 ms)
{
	const UINT64 until = GetTickCount64() + ms;
	do
	{
		const double at = nowMs();
		turn();
		inBridge += nowMs() - at;
		usleep(2000);
	} while (GetTickCount64() < until);
}
static void finish(const char* name)
{
	const UINT64 drawn = GetTickCount64() - startAt;
	const double perSecond = drawn ? shown * 1000.0 / (double)drawn : 0.0;
	const double still = longestStill;
	/* Everything owed goes out, and the browser catches up. */
	for (int i = 0; i < 200 && has_pending_regions(g_session); i++)
	{
		turn();
		usleep(20000);
	}
#ifndef OLD_BRIDGE
	if (!slowKbps)
	{
		usleep(50000);
		if (unshown)
		{
			printf("FAIL %u updates left without the end of a frame\n", unshown);
			failures++;
		}
	}
#endif
	static UINT32 fence = FENCE;
	BYTE mark[4];
	put_u32(mark, ++fence);
	wire_send(g_session, "FEND", mark, sizeof(mark));
	while (fenceSeen != fence)
		usleep(2000);
	const UINT64 settled = lastFrameMs > startAt + drawn ? lastFrameMs - startAt - drawn : 0;

	UINT32 wrong = 0, worst = 0;
	pthread_mutex_lock(&canvasLock);
	for (UINT32 y = 0; y < H; y++)
		for (UINT32 x = 0; x < W; x++)
		{
			const BYTE* a = surface.data + y * (size_t)surface.scanline + x * 4u;
			const BYTE* b = canvas + ((size_t)y * W + x) * 4u;
			UINT32 d = 0;
			for (int k = 0; k < 3; k++)
			{
				const UINT32 e = (UINT32)abs((int)a[k] - (int)b[2 - k]);
				d = e > d ? e : d;
			}
			if (d)
				wrong++;
			if (d > worst)
				worst = d;
		}
	const UINT64 sent = received - bytesAt;
	const UINT32 pics = pictures - picturesAt, cps = copies - copiesAt;
	pthread_mutex_unlock(&canvasLock);

	/* Photographs are sent lossy, on purpose. */
	const BOOL lossy = strstr(name, "photo") != NULL;
	const BOOL ok = lossy ? worst < 90 : wrong == 0;
	if (!ok)
		failures++;
#ifndef OLD_BRIDGE
	if (bareCopies)
	{
		printf("FAIL %u copies shown without what they uncovered\n", bareCopies);
		failures++;
		bareCopies = 0;
	}
#endif
	printf("%-4s %-28s %8llu KB  %5u pictures %4u copies  %6.1f ms/update (max %5.1f)  "
	       "behind %4llu ms  shown %5.1f/s, still %4.0f ms  wrong %u\n",
	       ok ? "ok" : "FAIL", name, (unsigned long long)(sent / 1024u), pics, cps,
	       updates ? inBridge / updates : 0.0, longest, (unsigned long long)settled, perSecond, still, wrong);
	fflush(stdout);
}

int main(int argc, char* argv[])
{
	if (argc == 3 && !strcmp(argv[1], "--slow-link"))
		slowKbps = atoi(argv[2]);
	signal(SIGPIPE, SIG_IGN);
	if (!freopen("/dev/null", "w", stderr))
		return 2;

	int pair[2];
	socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
	peer = pair[1];

	termixContext* ctx = calloc(1, sizeof(termixContext));
	ctx->sock = pair[0];
	pthread_mutex_init(&ctx->writeLock, NULL);
	pthread_mutex_init(&ctx->clipboardLock, NULL);
	/* handle_input wants an input channel before it looks at a frame. */
	ctx->context.input = calloc(1, 4096);
	g_session = ctx;
	canvas = calloc((size_t)W * H, 4u);
	/* Padded past the desktop, as Windows pads it. */
	surface.width = W;
	surface.height = H + 8u;
	surface.scanline = W * 4u;
	surface.format = PIXEL_FORMAT_BGRX32;
	surface.data = calloc((size_t)W * (H + 8u), 4u);
	region16_init(&surface.invalidRegion);
	InitializeCriticalSection(&gfx.mux);
	gfx.GetSurfaceIds = get_ids;
	gfx.GetSurfaceData = get_data;
	gdi_EndFrameFn = gdi_end;
	gdi_SurfaceCommandFn = gdi_command;
#ifdef OLD_BRIDGE
	gfx.UpdateSurfaces = update;
#else
	pthread_mutex_init(&ctx->paintLock, NULL);
	pthread_mutex_init(&ctx->marksLock, NULL);
	ctx->copyRects = TRUE;
	gdi_SurfaceToSurfaceFn = gdi_copy;
	gdi_UpdateSurfacesFn = update;
	gfx.UpdateSurfaces = tx_UpdateSurfaces;
	shadow_reset(ctx, W, H);
#endif

	pthread_t reader;
	pthread_create(&reader, NULL, browser, NULL);
	pthread_t link;
	pthread_create(&link, NULL, relay, NULL);

	UINT32* desk = page(0);
	begin();
	draw(desk, 0, 0, W, H);
	timed_end_frame();
	pace(30);
	finish("first full screen");

	begin();
	for (int i = 0; i < 10; i++)
	{
		draw(desk, 0, 0, W, H);
		timed_end_frame();
		pace(33);
	}
	finish("repaint, nothing changed");

	/* Typing: one glyph cell at a time. */
	begin();
	for (UINT32 i = 0; i < 60; i++)
	{
		for (UINT32 y = 0; y < 14; y++)
			for (UINT32 x = 0; x < 8; x++)
				desk[(500 + y) * W + 100 + i * 9 + x] = 0xFF000000 | noise(i * 991 + y * 17 + x);
		draw(desk, 100 + i * 9, 500, 8, 14);
		timed_end_frame();
		pace(16);
	}
	finish("typing");

	/* Scrolling, the way a server that offers copies sends it. */
	UINT32 at = 0;
	begin();
	for (int i = 0; i < 90; i++)
	{
		at += 18;
		free(desk);
		desk = page(at);
		if (i == 0)
		{
			draw(desk, 0, 0, W, H); /* clears what typing left */
			timed_end_frame();
			continue;
		}
		move(0, 58, W, H - 58, 0, 40);
		draw(desk, 0, H - 18, W, 18);
		timed_end_frame();
		pace(16);
	}
	draw(desk, 0, 0, W, H);
	timed_end_frame();
	finish("scroll with copies");

	/* And the way one that does not sends it: the whole page again. */
	begin();
	for (int i = 0; i < 90; i++)
	{
		at += 18;
		free(desk);
		desk = page(at);
		draw(desk, 0, 0, W, H);
		timed_end_frame();
		pace(16);
	}
	finish("scroll, repainted");

	/* A window dragged down and to the right over the page. */
	begin();
	UINT32 wx = 100, wy = 100;
	UINT32* scene = malloc((size_t)W * H * 4u);
	for (int i = 0; i < 90; i++)
	{
		const UINT32 nx = wx + (i ? 9 : 0), ny = wy + (i ? 4 : 0);
		if (i)
			move(wx, wy, 700, 450, nx, ny);
		memcpy(scene, desk, (size_t)W * H * 4u);
		for (UINT32 y = 0; y < 450; y++)
			for (UINT32 x = 0; x < 700; x++)
				scene[(ny + y) * W + nx + x] =
				    y < 30 ? 0xFF3060C0 : desk[((y + 300) % H) * W + x] ^ 0x00101010;
		if (!i)
			draw(scene, nx, ny, 700, 450);
		else
		{
			draw(scene, wx, wy, 700, ny - wy);
			draw(scene, wx, wy, nx - wx, 450);
		}
		timed_end_frame();
		wx = nx;
		wy = ny;
		pace(16);
	}
	finish("window drag with copies");

	/* Quick, large steps: the strips alone are more than goes out at once. */
	begin();
	for (int i = 0; i < 40; i++)
	{
		const UINT32 nx = i % 2 ? wx - 130 : wx + 130, ny = i % 2 ? wy - 60 : wy + 60;
		move(wx, wy, 700, 450, nx, ny);
		memcpy(scene, desk, (size_t)W * H * 4u);
		if (i % 2)
		{
			draw(scene, wx, ny + 450, 700, 60);
			draw(scene, nx + 700, wy, 130, 450);
		}
		else
		{
			draw(scene, wx, wy, 700, 60);
			draw(scene, wx, wy, 130, 450);
		}
		timed_end_frame();
		wx = nx;
		wy = ny;
		pace(4);
	}
	finish("window thrown about");

	/*
	 * A large window over a busy desktop at the rate Windows sends it, which
	 * is about what a 10 Mbit link carries: 30 steps a second, each uncovering
	 * some 30 KB once compressed, and 150 KB for the window itself. Those are
	 * the sizes a real session logged. Run with --slow-link 10000, it starts
	 * behind a full repaint, and whether it recovers is the point.
	 */
	{
		const UINT32 bw = 900, bh = 600;
		UINT32 bx = 0, by = 0;
		for (UINT32 i = 0; i < W * H; i++)
			desk[i] = 0xFF303040u + (noise(i * 2654435761u + 1u) >> 13) % 4u * 0x00201810u;
		memcpy(scene, desk, (size_t)W * H * 4u);
		for (UINT32 y = 0; y < bh; y++)
			for (UINT32 x = 0; x < bw; x++)
				scene[y * W + x] = desk[((y + 300) % H) * W + x] ^ 0x00808080;
		begin();
		draw(scene, 0, 0, W, H);
		timed_end_frame();
		for (int i = 0; i < 150; i++)
		{
			const int leg = i % 20;
			const UINT32 nx = leg < 10 ? bx + 90 : bx - 90, ny = leg < 10 ? by + 40 : by - 40;
			move(bx, by, bw, bh, nx, ny);
			memcpy(scene, desk, (size_t)W * H * 4u);
			if (leg < 10)
			{
				draw(scene, bx, by, bw, 40);
				draw(scene, bx, by, 90, bh);
			}
			else
			{
				draw(scene, bx, ny + bh, bw, 40);
				draw(scene, nx + bw, by, 90, bh);
			}
			timed_end_frame();
			bx = nx;
			by = ny;
			pace(33);
		}
		finish("large window, 30 steps/s");
		free(desk);
		desk = page(at);
	}

	/* A command outside any frame has nobody but the session loop to send it. */
	begin();
	for (UINT32 i = 0; i < 20u * W; i++)
		scene[i] = 0xFF00AA55;
	draw(scene, 0, 0, W, 20);
	gfx.UpdateSurfaces(&gfx);
	pace(40);
#ifndef OLD_BRIDGE
	finish("outside a frame");
#endif

	/* A picture: smooth enough to be one, distinct enough to be told apart. */
	begin();
	for (int i = 0; i < 30; i++)
	{
		for (UINT32 y = 0; y < 480; y++)
			for (UINT32 x = 0; x < 640; x++)
				scene[(300 + y) * W + 600 + x] =
				    0xFF000000 | (((x + (UINT32)i * 3) * 255 / 760) << 16) |
				    ((y * 255 / 480) << 8) | (((x ^ y) + (UINT32)i) & 0x3F);
		draw(scene, 600, 300, 640, 480);
		timed_end_frame();
		pace(33);
	}
	finish("photo-like animation");

#ifndef OLD_BRIDGE
	/* A browser without CPYR gets the same picture without it. */
	ctx->copyRects = FALSE;
	begin();
	move(0, 58, W, H - 58, 0, 40);
	timed_end_frame();
	pace(30);
	finish("old browser, photo below");
	if (copies != copiesAt)
	{
		printf("FAIL a copy went to a browser that cannot do it\n");
		failures++;
	}
	/* The whole desktop again after a resize cleared the canvas. */
	pthread_mutex_lock(&canvasLock);
	memset(canvas, 0, (size_t)W * H * 4u);
	pthread_mutex_unlock(&canvasLock);
	shadow_reset(ctx, W, H);
	begin();
	draw(desk, 0, 0, W, H);
	timed_end_frame();
	pace(30);
	finish("after a resize");
#endif
	printf("%s\n", failures ? "FAILED" : "all scenes match");
	return failures ? 1 : 0;
}
