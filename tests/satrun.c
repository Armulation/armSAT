/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * satrun bios frames [disc]: runs headless. SATRUN_SHOTS=prefix saves pictures (PPM) at
 * SATRUN_AT=frame,frame...; ARQ_SAT_JIT=0 turns the SH-2 recompiler off (AArch64); SATRUN_THREAD=0 draws the VDP2 picture inline; SATRUN_STATE=frame saves the state there and at the end loads it, runs
 * the rest again and checks the pictures come out the same; SATRUN_PAD=from-to:mask,... holds pad 1's buttons (SMPC_SetPad's order)
 * over frames; SATRUN_CART=hex overrides the cartridge (CART_*) Mednafen's table picks; SATRUN_RTC=0 leaves the clock unset (=seconds since 1970 sets a fixed time); SATRUN_EVERY=n prints the frame, the master SH-2's PC and a hash of the
 * picture every n frames; SATRUN_PARK=0 doesn't skip through the SH-2s' wait loops;
 * SATRUN_FROM=frame times (and profiles) only the frames after it; SATRUN_MODE=fast|balanced|exact picks the mode (sat.h, Exact by default); SATRUN_WAV=path saves the sound; SATDBG=mask turns on Mednafen's debug messages (sat.h SS_DBG_*). */
#define _GNU_SOURCE
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
#include <ucontext.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "disc.h"
#include "game.h"
#include "parts.h"
#include "sh2.h"
#include "sh2jit.h"
#include "vdp2_render.h"
#include "gfx-host.h"
#include "vdp1_gl.h"

// SATRUN_GPU=scale: the VDP1 drawn on the GPU too, on a gfx device of its own with no window (GL on EGL, or
// with SATRUN_VK=1 Vulkan).
static struct GfxOwnHost gpuOwn;
static struct GfxHost gpuHost;
static GfxDevice* gpuDevice;
static int gpuMixed;

static void ppmWord(uint8_t* rgb, uint16_t w)
{
	// An RGB word as its color, a palette code as a gray of its low bits.
	if (w & 0x8000) {
		rgb[0] = (w & 31) << 3;
		rgb[1] = ((w >> 5) & 31) << 3;
		rgb[2] = ((w >> 10) & 31) << 3;
	} else {
		rgb[0] = rgb[1] = rgb[2] = (w * 37) & 0xFF;
	}
}

// The displayed VDP1 frame buffer as the software and the GPU have it: prefix-sw.ppm, prefix-gpu.ppm,
// and how many of the software's pixels the GPU's pixel at the same place matches.
static void gpuCompare(const char* prefix)
{
	static uint16_t sw[256][512];
	int scale = 1;
	if (!VDP1_GetLineHi(0, 512, &scale, NULL)) {
		printf("GPU: this frame buffer mode is the software's\n");
		return;
	}
	const int W = 512 * scale;
	uint8_t* hi = malloc((size_t) W * 256 * scale * 3);
	long same = 0, drawn = 0, drawnSame = 0;
	for (int y = 0; y < 256; y++) {
		static uint16_t* g;
		if (!g) {
			g = malloc((size_t) W * scale * sizeof(uint16_t));
		}
		VDP1_GetLineHi(y, 512, &scale, g);
		for (int i = 0; i < W * scale; i++) {
			ppmWord(hi + ((size_t) y * scale * W + i) * 3, g[i]);
		}
		static uint16_t gl0[512];
		for (int x = 0; x < 512; x++) {
			gl0[x] = g[(size_t) (scale / 2) * W + x * scale + scale / 2];
		}
		VDP1_GetLine(y, sw[y], 512, 0, 0, 0, 0);
		for (int x = 0; x < 512; x++) {
			same += sw[y][x] == gl0[x];
			if (sw[y][x] || gl0[x]) {
				drawn++;
				drawnSame += sw[y][x] == gl0[x];
			}
		}
	}
	char path[1100];
	snprintf(path, sizeof(path), "%s-gpu.ppm", prefix);
	FILE* f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6 %d %d 255\n", W, 256 * scale);
		fwrite(hi, 3, (size_t) W * 256 * scale, f);
		fclose(f);
	}
	snprintf(path, sizeof(path), "%s-sw.ppm", prefix);
	f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6 512 256 255\n");
		for (int y = 0; y < 256; y++) {
			for (int x = 0; x < 512; x++) {
				uint8_t rgb[3];
				ppmWord(rgb, sw[y][x]);
				fwrite(rgb, 1, 3, f);
			}
		}
		fclose(f);
	}
	free(hi);
	printf("GPU at %dx: %.2f%% of the frame buffer matches the software's, %.2f%% of its %ld drawn pixels\n", scale, 100.0 * same / (512 * 256), drawn ? 100.0 * drawnSame / drawn : 100.0, drawn);
}

// SATRUN_PROF=file: the program counter every 100 us of the emulation thread's CPU time, for a profile without perf.
static uintptr_t profPC[1 << 22];
static unsigned profN;

static void profSample(int sig, siginfo_t* si, void* uc)
{
	(void) sig, (void) si;
	if (profN < sizeof(profPC) / sizeof(profPC[0])) {
#if defined(__aarch64__)
		profPC[profN++] = ((ucontext_t*) uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
		profPC[profN++] = ((ucontext_t*) uc)->uc_mcontext.gregs[REG_RIP];
#endif
	}
}

// (The emulation's thread only: the others run beside it.)
static timer_t profTimer;
static void profStart(void)
{
	struct sigevent ev;
	memset(&ev, 0, sizeof(ev));
	ev.sigev_notify = SIGEV_THREAD_ID;
	ev.sigev_signo = SIGPROF;
	ev._sigev_un._tid = gettid();
	// SATRUN_PROFTASK=n: the nth thread (by thread id) instead.
	if (getenv("SATRUN_PROFTASK")) {
		int want = atoi(getenv("SATRUN_PROFTASK")), tids[64], n = 0;
		DIR* d = opendir("/proc/self/task");
		for (struct dirent* de; d && (de = readdir(d)) && n < 64;) {
			if (de->d_name[0] != '.') {
				tids[n++] = atoi(de->d_name);
			}
		}
		if (d) {
			closedir(d);
		}
		for (int i = 0; i < n; i++) {
			for (int j = i + 1; j < n; j++) {
				if (tids[j] < tids[i]) {
					int t = tids[i]; tids[i] = tids[j]; tids[j] = t;
				}
			}
		}
		if (want < n) {
			ev._sigev_un._tid = tids[want];
			fprintf(stderr, "profiling thread %d of %d\n", want, n);
		}
	}
	if (timer_create(CLOCK_THREAD_CPUTIME_ID, &ev, &profTimer) == 0) {
		const struct itimerspec it = { { 0, 100000 }, { 0, 100000 } };
		timer_settime(profTimer, 0, &it, NULL);
	}
}

// A crash: where, for debugging native code.
static void crashReport(int sig, siginfo_t* si, void* ucv)
{
	ucontext_t* uc = ucv;
	(void) uc;
	uintptr_t cs, cb, ce;
	sh2JitCodeRange(&cs, &cb, &ce);
	fprintf(stderr, "signal %d at fault address %p; code %lx stubs-end %lx\n", sig, si->si_addr, (unsigned long) cs, (unsigned long) cb);
	for (int c = 0; c < 2; c++) {
		fprintf(stderr, "cpu%d PC %08x ts %d Pipe_ID %08x Pipe_IF %08x EPending %08x FRT %d resume %p\n", c, CPU[c].PC, CPU[c].timestamp, CPU[c].Pipe_ID, CPU[c].Pipe_IF, CPU[c].EPending, CPU[c].FRT_WDT_NextTS, CPU[c].jit_resume);
	}
	fprintf(stderr, "mem_ts %d\n", SH7095_mem_timestamp);
#if defined(__aarch64__)
	fprintf(stderr, "pc %llx (code+%llx) lr %llx (code+%llx)\n", (unsigned long long) uc->uc_mcontext.pc, (unsigned long long) (uc->uc_mcontext.pc - cs),
		(unsigned long long) uc->uc_mcontext.regs[30], (unsigned long long) (uc->uc_mcontext.regs[30] - cs));
	for (int r = 0; r < 31; r++) {
		fprintf(stderr, "x%d=%llx%s", r, (unsigned long long) uc->uc_mcontext.regs[r], r % 4 == 3 ? "\n" : " ");
	}
	fprintf(stderr, "\n");
#endif
	_exit(3);
}

// SATRUN_PMU=1: hardware counters over the run (perf_event_open, no perf tool needed).
static const struct { uint32_t type; uint64_t config; const char* name; } pmuEvents[] = {
	{ PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, "cycles" },
	{ PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, "instructions" },
	{ PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES, "branch-misses" },
	{ PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1I | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), "L1I-misses" },
	{ PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), "L1D-misses" },
	{ PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_ITLB | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16), "iTLB-misses" },
};
static int pmuFd[6];

static void pmuStart(void)
{
	for (unsigned i = 0; i < 6; i++) {
		struct perf_event_attr a;
		memset(&a, 0, sizeof(a));
		a.size = sizeof(a);
		a.type = pmuEvents[i].type;
		a.config = pmuEvents[i].config;
		a.exclude_kernel = 1;
		pmuFd[i] = syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
	}
}

static void pmuReport(void)
{
	for (unsigned i = 0; i < 6; i++) {
		uint64_t v = 0;
		if (pmuFd[i] >= 0 && read(pmuFd[i], &v, sizeof(v)) == sizeof(v)) {
			printf("%s %llu\n", pmuEvents[i].name, (unsigned long long) v);
		}
	}
}

static uint32_t pixels1[704 * 576];
static int32_t lineWidths1[576];
static uint32_t* pixels = pixels1;
static int32_t* lineWidths = lineWidths1;
static int16_t sound[2 * 2048];

static bool atFrame(const char* list, int frame)
{
	for (const char* p = list; p && *p;) {
		if (atoi(p) == frame) {
			return true;
		}
		p = strchr(p, ',');
		if (p) {
			p++;
		}
	}
	return false;
}

static void savePicture(const struct SatFrame* f, const char* path)
{
	int w = 0;
	for (int y = f->y; y < f->y + f->h; y++) {
		if (f->lineWidths[y] > w) {
			w = f->lineWidths[y];
		}
	}
	FILE* out = fopen(path, "wb");
	if (!out || !w) {
		if (out) {
			fclose(out);
		}
		return;
	}
	fprintf(out, "P6 %d %d 255\n", w, f->h);
	for (int y = f->y; y < f->y + f->h; y++) {
		const uint32_t* row = f->pixels + y * f->pitch + f->x;
		for (int x = 0; x < w; x++) {
			uint32_t c = x < f->lineWidths[y] ? row[x] : 0;
			uint8_t rgb[3] = { (uint8_t) (c >> 16), (uint8_t) (c >> 8), (uint8_t) c };
			fwrite(rgb, 1, 3, out);
		}
	}
	fclose(out);
}

// SATRUN_PAD's buttons for a frame.
static uint16_t padAt(int i)
{
	uint16_t pad = 0;
	for (const char* p = getenv("SATRUN_PAD"); p && *p;) {
		int from = 0, to = 0;
		unsigned mask = 0;
		if (sscanf(p, "%d-%d:%x", &from, &to, &mask) == 3 && i >= from && i <= to) {
			pad |= mask;
		}
		p = strchr(p, ',');
		p = p ? p + 1 : NULL;
	}
	return pad;
}

static uint64_t hashPicture(const struct SatFrame* f)
{
	uint64_t h = 1469598103934665603ULL;
	for (int y = f->y; y < f->y + f->h; y++) {
		const uint32_t* row = f->pixels + y * f->pitch + f->x;
		for (int x = 0; x < f->lineWidths[y]; x++) {
			h = (h ^ (row[x] & 0xFFFFFF)) * 1099511628211ULL;
		}
	}
	return h;
}

// SATRUN_DSPFUZZ=n: after the first frame, n random SCU DSP programs (no DMA), loaded and started
// through its ports, each run for 8192 cycles; then exit. With ARQ_SAT_DSPJIT=2 the recompiler is checked on them.
static uint32_t fuzzRand(uint64_t* s)
{
	*s = *s * 6364136223846793005ULL + 1442695040888963407ULL;
	return *s >> 32;
}

static void dspPort(unsigned reg, uint32_t v)
{
	SCU_FromSH2_BusRW_DB(0x05FE0000 | reg, &v, 4, true, NULL);
}

static uint32_t dspWord(uint64_t* s)
{
	const unsigned k = fuzzRand(s) % 100;
	const uint32_t w = fuzzRand(s);
	if (k < 70) {
		return w & 0x3FFFFFFF;
	}
	if (k < 82) {
		return 0x80000000 | (w & 0x3FFFFFFF);
	}
	if (k < 90) {
		return 0xD0000000 | (w & 0x0FFFFFFF);
	}
	if (k < 95) {
		return 0xE0000000;
	}
	if (k < 98) {
		return 0xE8000000;
	}
	if (k < 99) {
		return 0xF0000000 | (w & 0x08000000);
	}
	return 0x40000000 | (w & 0x3FFFFFFF);
}

static void dspFuzz(unsigned programs)
{
	uint64_t seed = 1;
	for (unsigned n = 0; n < programs; n++) {
		dspPort(0x80, 0);
		dspPort(0x80, 1u << 15);
		for (unsigned i = 0; i < 256; i++) {
			dspPort(0x84, dspWord(&seed));
		}
		dspPort(0x88, 0);
		for (unsigned i = 0; i < 256; i++) {
			dspPort(0x8C, fuzzRand(&seed));
		}
		dspPort(0x80, 1u << 15);
		dspPort(0x80, 1u << 16);
		for (unsigned t = 0; t < 8192; t += 64) {
			SH7095_mem_timestamp += 64;
			SCU_UpdateDSP(SH7095_mem_timestamp);
		}
	}
	printf("%u DSP programs run\n", programs);
}

int main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: satrun bios frames [disc]\n");
		return 2;
	}
	FILE* bf = fopen(argv[1], "rb");
	if (!bf) {
		fprintf(stderr, "can't read %s\n", argv[1]);
		return 1;
	}
	static uint8_t bios[524288];
	size_t biosSize = fread(bios, 1, sizeof(bios), bf);
	fclose(bf);
	const int frames = atoi(argv[2]);
	if (getenv("SATDBG")) {
		ss_dbg_mask = strtoul(getenv("SATDBG"), NULL, 0);
	}
	struct Disc* disc = NULL;
	if (argc > 3) {
		disc = discOpen(argv[3]);
		if (!disc) {
			fprintf(stderr, "can't open %s\n", argv[3]);
			return 1;
		}
	}
	struct SatGame game;
	satIdentify(disc, &game);
	// The disc's area, else the BIOS's: Japanese BIOSes (sega_10x) Japan, others North America.
	unsigned area = game.saturn ? game.area : strstr(argv[1], "sega_10") ? SMPC_AREA_JP : SMPC_AREA_NA;
	if (getenv("SATRUN_AREA")) {
		area = strtoul(getenv("SATRUN_AREA"), NULL, 0);
	}
	int cart = game.cartKnown ? game.cartType : CART_BACKUP_MEM;
	if (getenv("SATRUN_CART")) {
		cart = strtol(getenv("SATRUN_CART"), NULL, 16);
	}
	if (disc) {
		printf("disc %s, area %x, cartridge %x, workarounds %x\n", game.sgid, area, cart, game.hacks);
	}
	if (getenv("SATRUN_MODE")) {
		satMode = satModeNamed(getenv("SATRUN_MODE"));
	}
	if (getenv("SATRUN_PARK")) {
		sh2IdleOn = atoi(getenv("SATRUN_PARK"));
	}
	if (!satInit(bios, biosSize, area, cart, NULL, 0, game.hacks)) {
		fprintf(stderr, "the BIOS isn't 512 KiB\n");
		return 1;
	}
	// The clock set from the host's, as Mednafen does by default (SATRUN_RTC=0 leaves it unset;
	// SATRUN_RTC=seconds since 1970 sets that time, the same on every run).
	const long long rtc = getenv("SATRUN_RTC") ? atoll(getenv("SATRUN_RTC")) : 1;
	if (rtc) {
		time_t now = rtc > 1 ? (time_t) rtc : time(NULL);
		struct tm ht;
		if (rtc > 1) {
			gmtime_r(&now, &ht);
		} else {
			localtime_r(&now, &ht);
		}
		SMPC_SetRTC(&ht, 0);
	}
	CDB_SetDisc(false, disc);
	// SATRUN_THREAD=0: the VDP2 picture drawn inline instead of on its own thread.
	if (getenv("SATRUN_THREAD")) {
		VDP2REND_SetThreaded(atoi(getenv("SATRUN_THREAD")));
	}
	// SATRUN_LINES=0: no second thread drawing lines.
	if (getenv("SATRUN_LINES")) {
		VDP2REND_SetLineThread(atoi(getenv("SATRUN_LINES")));
	}
	// SATRUN_DELAY=1: each picture a frame late.
	if (getenv("SATRUN_DELAY")) {
		VDP2REND_SetFrameDelay(atoi(getenv("SATRUN_DELAY")));
	}

	const char* shots = getenv("SATRUN_SHOTS");
	const char* at = getenv("SATRUN_AT");
	const int every = getenv("SATRUN_EVERY") ? atoi(getenv("SATRUN_EVERY")) : 0;
	struct SatFrame f = { pixels, 704, lineWidths, 0, 0, 0, 0, sound, 2048, 0, false, false, 1 };
	{
		struct sigaction cr;
		memset(&cr, 0, sizeof(cr));
		cr.sa_sigaction = crashReport;
		cr.sa_flags = SA_SIGINFO;
		sigaction(SIGSEGV, &cr, NULL);
		sigaction(SIGBUS, &cr, NULL);
		sigaction(SIGILL, &cr, NULL);
		// SATRUN_WATCHDOG=seconds: where it is when that runs out.
		if (getenv("SATRUN_WATCHDOG")) {
			sigaction(SIGALRM, &cr, NULL);
			alarm(atoi(getenv("SATRUN_WATCHDOG")));
		}
	}
	if (getenv("SATRUN_GPU")) {
		char error[256] = "";
		// (SATRUN_VALIDATION=1: Khronos' validation layer on Vulkan, the driver's debug output on GL;
		// SATRUN_SHADER_CACHE: a folder for the compiled programs, kept between runs.)
		gpuOwn = (struct GfxOwnHost) { .vulkan = getenv("SATRUN_VK") && atoi(getenv("SATRUN_VK")),
		                               .validation = getenv("SATRUN_VALIDATION") && atoi(getenv("SATRUN_VALIDATION")),
		                               .application = "satrun", .cacheDirectory = getenv("SATRUN_SHADER_CACHE") };
		gpuHost = gfxOwnHost(&gpuOwn);
		gpuDevice = gpuHost.make(gpuHost.user, error, sizeof(error));
		if (!gpuDevice || !vdp1GlInit(gpuDevice, atoi(getenv("SATRUN_GPU")), error, sizeof(error))) {
			fprintf(stderr, "no GPU drawing: %s\n", error);
		} else {
			// SATRUN_SMOOTH=1: at 1x too, the quads of the path for higher scales instead of the VDP1's own lines.
			vdp1GlSetExact(!(getenv("SATRUN_SMOOTH") && atoi(getenv("SATRUN_SMOOTH"))));
			fprintf(stderr, "GPU: %s%s\n", gfxCaps(gpuDevice)->renderer, vdp1GlExact() ? ", the VDP1's lines" : "");
			VDP1_GpuSync();
			// The picture at the GPU's scale.
			f.scale = vdp1GlScale();
			f.pitch = 704 * f.scale;
			f.pixels = pixels = calloc((size_t) f.pitch * 576 * f.scale, sizeof(uint32_t));
			f.lineWidths = lineWidths = calloc((size_t) 576 * f.scale, sizeof(int32_t));
			// SATRUN_GPUMIX=1: the VDP2's mixing left to the GPU, read back into the picture.
			VDP2REND_SetCompose(getenv("SATRUN_GPUMIX") && atoi(getenv("SATRUN_GPUMIX")));
		}
	}
	const int timeFrom = getenv("SATRUN_FROM") ? atoi(getenv("SATRUN_FROM")) : 0;
	if (getenv("SATRUN_PROF")) {
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = profSample;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigaction(SIGPROF, &sa, NULL);
		if (!timeFrom) {
			profStart();
		}
	}
	if (getenv("SATRUN_PMU")) {
		pmuStart();
	}
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	extern int satTraceBus;
	const int traceAt = getenv("SATRUN_TRACE") ? atoi(getenv("SATRUN_TRACE")) : -1;
	const int stateAt = getenv("SATRUN_STATE") ? atoi(getenv("SATRUN_STATE")) : 0;
	struct StateMem state = { NULL, 0, 0, false };
	uint64_t* hashes = calloc(frames + 1, sizeof(uint64_t));
	uint64_t soundHash = 1469598103934665603ULL;
	// SATRUN_WAV=path: the sound as a WAV file (16-bit stereo, 44100 Hz).
	FILE* wav = getenv("SATRUN_WAV") ? fopen(getenv("SATRUN_WAV"), "wb") : NULL;
	uint32_t wavBytes = 0;
	if (wav) {
		fwrite("RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0\x44\xAC\0\0\x10\xB1\x02\0\x04\0\x10\0data\0\0\0\0", 1, 44, wav);
	}
	for (int i = 1; i <= frames; i++) {
		if (i == 2 && getenv("SATRUN_DSPFUZZ")) {
			dspFuzz(atoi(getenv("SATRUN_DSPFUZZ")));
			return 0;
		}
		if (i == timeFrom + 1 && timeFrom) {
			clock_gettime(CLOCK_MONOTONIC, &t0);
			if (getenv("SATRUN_PROF")) {
				profStart();
			}
		}
		if (i == stateAt + 1 && stateAt) {
			struct StateMem count = { NULL, 0, 0, false };
			satStateAction(&count, false);
			state.data = malloc(count.pos);
			state.len = count.pos;
			satStateAction(&state, false);
			printf("state saved after frame %d: %zu bytes\n", stateAt, state.len);
		}
		satTraceBus = (i == traceAt);
		SMPC_SetPad(0, padAt(i));
		f.pixels = pixels;
		f.lineWidths = lineWidths;
		satEmulateFrame(&f);
		{
			const struct Vdp2Compose* const comp = vdp1GlOn() ? VDP2REND_Compose() : NULL;
			const int scale = f.scale > 1 ? f.scale : 1;
			bool all = comp != NULL;
			for (int line = f.y / scale; comp && line < (f.y + f.h) / scale; line++) {
				all = all && line < COMPOSE_LINES && comp->kind[line] == 1;
			}
			const int w = lineWidths[f.y];
			if (all && w > 4 && vdp2GlCompose(comp, w, f.h, vdp1GlTarget(w, f.h), false)) {
				vdp1GlReadTarget(w, f.h, pixels + f.y * f.pitch + f.x, f.pitch);
				gpuMixed++;
			}
			// (The host ends gfx's turn at each picture, as a frontend showing it would.)
			if (gpuDevice && gpuHost.frame) {
				gpuHost.frame(gpuHost.user, gpuDevice, NULL);
			}
		}
		hashes[i] = hashPicture(&f);
		for (int k = 0; k < f.soundFrames * 2; k++) {
			soundHash = (soundHash ^ (uint16_t) sound[k]) * 1099511628211ULL;
		}
		if (wav) {
			wavBytes += fwrite(sound, 4, f.soundFrames, wav) * 4;
		}
		if (shots && atFrame(at, i)) {
			char path[1024];
			snprintf(path, sizeof(path), "%s-%05d.ppm", shots, i);
			savePicture(&f, path);
		}
		if (every && i % every == 0) {
			printf("frame %5d pc %08x slave %08x picture %016llx (%dx%d) sound %016llx\n", i, CPU[0].PC, CPU[1].PC, (unsigned long long) hashPicture(&f), f.lineWidths[f.y], f.h, (unsigned long long) soundHash);
			fflush(stdout);
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	if (wav) {
		const uint32_t sizes[2] = { wavBytes + 36, wavBytes };
		fseek(wav, 4, SEEK_SET);
		fwrite(&sizes[0], 4, 1, wav);
		fseek(wav, 40, SEEK_SET);
		fwrite(&sizes[1], 4, 1, wav);
		fclose(wav);
	}
	if (state.data) {
		state.pos = 0;
		if (!satStateAction(&state, true)) {
			printf("state load failed\n");
			return 1;
		}
		int same = 0;
		for (int i = stateAt + 1; i <= frames; i++) {
			SMPC_SetPad(0, padAt(i));
			f.pixels = pixels;
			f.lineWidths = lineWidths;
			satEmulateFrame(&f);
			same += hashPicture(&f) == hashes[i];
		}
		printf("after loading the state: %d of %d frames the same\n", same, frames - stateAt);
	}
	double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	if (getenv("SATRUN_PMU")) {
		pmuReport();
	}
#ifdef SH2_PCPROF
	for (int c = 0; c < 2; c++) {
		printf("cpu%d PC %08x:", c, CPU[c].PC);
		for (int r = 0; r < 16; r++) {
			printf(" R%d=%08x", r, CPU[c].R[r]);
		}
		printf(" GBR %08x CCR %02x\n", CPU[c].GBR, CPU[c].CCR);
	}
	{
		void sh2PcProfReport(void);
		sh2PcProfReport();
	}
#endif
	if (getenv("SATRUN_PROF")) {
		timer_delete(profTimer);
		FILE* pf = fopen(getenv("SATRUN_PROF"), "w");
		if (pf) {
			uintptr_t cs, cb, ce;
			sh2JitCodeRange(&cs, &cb, &ce);
			fprintf(pf, "jit %lx %lx %lx\n", (unsigned long) cs, (unsigned long) cb, (unsigned long) ce);
			for (unsigned i = 0; i < profN; i++) {
				fprintf(pf, "%lx\n", (unsigned long) profPC[i]);
			}
			fclose(pf);
		}
	}
	if (sh2JitOn) {
		uint64_t blocks, runs, instrs;
		sh2JitStats(&blocks, &runs, &instrs);
		if (getenv("ARQ_SAT_JITSTATS")) {
			sh2JitPrintStats();
		}
		printf("recompiler: %llu blocks (%llu instructions), %llu block runs\n", (unsigned long long) blocks, (unsigned long long) instrs, (unsigned long long) runs);
	}
	{
		uint64_t found[2], turns[2], steps;
		sh2IdleStats(found, turns, &steps);
		printf("wait loops: master %llu found, %llu turns skipped; slave %llu parked, %llu turns skipped, %llu steps to catch up\n", (unsigned long long) found[0], (unsigned long long) turns[0],
		       (unsigned long long) found[1], (unsigned long long) turns[1], (unsigned long long) steps);
	}
	if (vdp1GlOn() && VDP2REND_Compose()) {
		printf("GPU mixed %d of %d frames\n", gpuMixed, frames);
	}
	if (vdp1GlOn()) {
		gpuCompare(getenv("SATRUN_GPUSHOT") ? getenv("SATRUN_GPUSHOT") : "gpu");
	}
	if (gpuDevice) {
		vdp1GlShutdown();
		gpuHost.drop(gpuHost.user, gpuDevice);
	}
	printf("%d frames in %.2f s (%.0f fps), pc %08x\n", frames - timeFrom, s, (frames - timeFrom) / s, CPU[0].PC);
	return 0;
}
