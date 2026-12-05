/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The libretro core. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "archive.h"
#include "disc.h"
#include "game.h"
#include "libretro.h"
#include "options.h"
#include "vdp1_gl.h"
#include "gfx-gl.h"
#include "gfx-vulkan.h"
#include <sys/stat.h>
#include "parts.h"
#include "vdp2_render.h"

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t log_cb;

static bool loaded;
static bool pal;
static char gamePath[4096];
// The disc's image: the game's path, or the image in its archive (Arqulators' archive.h), as the
// Archives option says
static char imagePath[8300];
static struct Archive* archive;
static char cartPath[4096];  // the cartridge's backup memory file
static struct Disc* disc;
static int discs, discIndex;
static bool trayOpen;
static struct SatGame game;
static int cartFlushCountdown;

// The emulator draws into this (up to 704x576), the frontend gets out (lines widened to one width).
static uint32_t* pixels;
static int32_t* lineWidths;
static uint32_t* out;
static int16_t sound[2 * 4096];
static int lastW, lastH;
// The OpenGL renderer's resolution (1 with the software renderer).
static int glScale = 1;

static void logNone(enum retro_log_level level, const char* fmt, ...)
{
	(void) level, (void) fmt;
}

unsigned retro_api_version(void)
{
	return RETRO_API_VERSION;
}

void retro_get_system_info(struct retro_system_info* info)
{
	memset(info, 0, sizeof(*info));
	info->library_name = "arqSAT";
	info->library_version = "0.1";
	info->valid_extensions = "cue|chd|m3u|zip|7z|ccd|iso|mds|ecm";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(struct retro_system_av_info* info)
{
	info->geometry.base_width = 330;
	info->geometry.base_height = pal ? 288 : 240;
	info->geometry.max_width = 704 * glScale;
	info->geometry.max_height = 576 * glScale;
	// As Beetle Saturn shows it: 352 dots over 6/7 of a 4:3 screen's width.
	info->geometry.aspect_ratio = 352.0f / (pal ? 256.0f : 240.0f) * 6.0f / 7.0f;
	// Mednafen's frame rates (Beetle Saturn's notes explain the NTSC one).
	info->timing.fps = pal ? 49.92012779552716 : 59.82650314089141;
	info->timing.sample_rate = 44100;
}

// ---- Discs: the discs of an .m3u, swapped with the tray open

static bool setEject(bool eject)
{
	trayOpen = eject;
	if (!loaded) {
		return true;
	}
	if (eject) {
		CDB_SetDisc(true, NULL);
	} else {
		discClose(disc);
		disc = discOpenIndex(imagePath, discIndex);
		CDB_SetDisc(false, disc);
	}
	return true;
}

static bool getEject(void)
{
	return trayOpen;
}

static unsigned getImageIndex(void)
{
	return discIndex;
}

static bool setImageIndex(unsigned index)
{
	if (!trayOpen || (int) index >= discs) {
		return false;
	}
	discIndex = index;
	return true;
}

static unsigned getNumImages(void)
{
	return discs;
}

static bool replaceImage(unsigned index, const struct retro_game_info* info)
{
	(void) index, (void) info;
	return false;
}

static bool addImage(void)
{
	return false;
}

#define CHOICES(...) { __VA_ARGS__, { NULL, NULL } }
static struct retro_core_option_v2_category categories[] = {
	{ "system", "System", "The console, its cartridge and BIOS settings." },
	{ "video", "Video", "The picture." },
	{ NULL, NULL, NULL },
};

static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_sat_mode", "Mode", NULL,
		"Exact follows the hardware's timing. Balanced and Fast loosen it for speed. Fastest is inaccurate: it drops "
		"timing the others keep. Applies when a game next starts.",
		NULL, "system", CHOICES({ "Exact", NULL }, { "Balanced", NULL }, { "Fast", NULL }, { "Fastest", NULL }), "Exact" },
	{ "arq_sat_archives", "Archives", NULL,
		"How a disc in a .zip or .7z is read. In Place reads it from the archive as it is (a .7z, or a CHD "
		"inside, goes to RAM). RAM refuses a disc it has no room for; Compressed RAM needs about a quarter "
		"less. Applies when a game next starts.",
		NULL, "system", { { "In Place", NULL }, { "RAM", NULL }, { "RAM, compressed", "Compressed RAM" }, { "Storage", NULL }, { NULL, NULL } }, "In Place" },
	{ "arq_sat_region", "System Region", NULL, "Auto takes the disc's. Applies when a game next starts.",
		NULL, "system", CHOICES({ "Auto", NULL }, { "Japan", NULL }, { "North America", NULL }, { "Europe", NULL }), "Auto" },
	{ "arq_sat_cart", "Cartridge", NULL, "Auto gives a game the cartridge it's known to need, else backup memory. Applies when a game next starts.",
		NULL, "system", CHOICES({ "Auto", NULL }, { "None", NULL }, { "Backup Memory", NULL }, { "1 MB RAM", NULL }, { "4 MB RAM", NULL }), "Auto" },
	{ "arq_sat_language", "BIOS Language", NULL, "Set with the clock, from the host's, when a game starts.",
		NULL, "system", CHOICES({ "English", NULL }, { "German", NULL }, { "French", NULL }, { "Spanish", NULL }, { "Italian", NULL }, { "Japanese", NULL }), "English" },
	{ "arq_sat_renderer", "Renderer", NULL,
		"Software draws everything on the CPU. OpenGL and Vulkan draw the sprites and polygons on the GPU too, at the "
		"Resolution below; backgrounds keep their own. Applies when a game next starts.",
		NULL, "video", CHOICES({ "Software", NULL }, { "OpenGL", NULL }, { "Vulkan", NULL }), "Software" },
	{ "arq_sat_resolution", "Resolution", NULL, "How many times the console's the OpenGL renderer's picture is. Applies when a game next starts.",
		NULL, "video", CHOICES({ "1x", NULL }, { "2x", NULL }, { "3x", NULL }, { "4x", NULL }), "2x" },
	{ "arq_sat_h_overscan", "Horizontal Overscan", NULL, "Show keeps the picture's side borders; Crop cuts them.",
		NULL, "video", CHOICES({ "Show", NULL }, { "Crop", NULL }), "Show" },
	{ "arq_sat_h_blend", "Horizontal Blend", NULL, "Softens dithering by blending neighbouring pixels.",
		NULL, "video", CHOICES({ "Off", NULL }, { "On", NULL }), "Off" },
	{ "arq_sat_video_delay", "Video Delay", NULL,
		"1 Frame shows each picture a frame later, so the CPU doesn't wait for the backgrounds to finish drawing: "
		"faster where they're heavy, at a frame more lag. Software renderer only.",
		NULL, "video", CHOICES({ "Off", NULL }, { "1 Frame", NULL }), "Off" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};
static struct retro_core_options_v2 options = { categories, optionDefinitions };

void retro_set_environment(retro_environment_t cb)
{
	environ_cb = cb;
	static struct retro_log_callback logging;
	log_cb = cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging) ? logging.log : logNone;
	bool noGame = false;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
	static struct retro_disk_control_callback diskControl = {
		setEject, getEject, getImageIndex, setImageIndex, getNumImages, replaceImage, addImage,
	};
	cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &diskControl);
	static const struct retro_controller_description pads[] = {
		{ "Control Pad", RETRO_DEVICE_JOYPAD },
	};
	static const struct retro_controller_info ports[] = { { pads, 1 }, { pads, 1 }, { NULL, 0 } };
	cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*) ports);
	static const struct retro_input_descriptor desc[] = {
#define PAD(port) \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "A" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "B" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "C" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "X" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Y" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Z" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "L" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "R" }, \
		{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" },
		PAD(0) PAD(1)
#undef PAD
		{ 0, 0, 0, 0, NULL },
	};
	cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void*) desc);
	optionsGive(cb, &options);
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void) cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }
void retro_set_controller_port_device(unsigned port, unsigned device) { (void) port, (void) device; }
void retro_init(void) {}
void retro_deinit(void) {}

static const char* option(const char* key)
{
	return optionValue(environ_cb, key);
}

static bool optionOn(const char* key, const char* value)
{
	return optionIs(environ_cb, key, value);
}

static bool hasExtension(const char* path, const char* ext)
{
	size_t n = strlen(path), e = strlen(ext);
	return n > e && !strcasecmp(path + n - e, ext);
}

static uint8_t* readFile(const char* path, size_t* size)
{
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* data = n > 0 ? malloc(n) : NULL;
	if (data && fread(data, 1, n, f) != (size_t) n) {
		free(data);
		data = NULL;
	}
	fclose(f);
	*size = data ? (size_t) n : 0;
	return data;
}

// A file from the system folder.
static uint8_t* readSystemFile(const char* name, size_t* size)
{
	const char* dir = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) || !dir) {
		return NULL;
	}
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return readFile(path, size);
}

static void applyVideoOptions(void)
{
	VDP2REND_SetVideoParams(true, 0, pal ? 287 : 239, !optionOn("arq_sat_h_overscan", "Crop"), optionOn("arq_sat_h_blend", "On"));
	VDP2REND_SetFrameDelay(optionOn("arq_sat_video_delay", "1 Frame"));
}

// The cartridge's backup memory to and from <saves>/<game>.bcr.
static void cartBackupPath(void)
{
	const char* dir = NULL;
	cartPath[0] = 0;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) || !dir) {
		return;
	}
	const char* base = strrchr(gamePath, '/');
	base = base ? base + 1 : gamePath;
	if (snprintf(cartPath, sizeof(cartPath), "%s/%s", dir, base) >= (int) sizeof(cartPath)) {
		cartPath[0] = 0;
		return;
	}
	char* dot = strrchr(cartPath, '.');
	if (dot && dot > strrchr(cartPath, '/')) {
		*dot = 0;
	}
	strncat(cartPath, ".bcr", sizeof(cartPath) - strlen(cartPath) - 1);
}

static void cartBackupLoad(void)
{
	size_t size, n;
	uint8_t* mem = CART_BackupMemory(&size);
	if (!mem || !cartPath[0]) {
		return;
	}
	uint8_t* data = readFile(cartPath, &n);
	if (data && n == size) {
		memcpy(mem, data, size);
	}
	free(data);
	CART_GetClearNVDirty();
}

static void cartBackupSave(void)
{
	size_t size;
	uint8_t* mem = CART_BackupMemory(&size);
	if (!mem || !cartPath[0]) {
		return;
	}
	FILE* f = fopen(cartPath, "wb");
	if (f) {
		fwrite(mem, 1, size, f);
		fclose(f);
	}
}

// ---- The GPU renderer: Arqulators' gfx on the frontend's OpenGL context or Vulkan device, the VDP1 drawn
// there (vdp1_gl.c), and the picture drawn straight into the frontend's

static struct retro_hw_render_callback hw;
static const struct retro_hw_render_interface_vulkan* vulkan;
static GfxDevice* gpu;
// Compiled programs (GL program binaries, Vulkan pipelines) are kept in system/arqSAT/cache, so a game started
// again doesn't compile them again.
static char cacheDir[4096];

static void gfxSaid(void* user, const char* message)
{
	(void) user;
	struct retro_log_callback log;
	if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) && log.log) {
		log.log(RETRO_LOG_WARN, "arqSAT: gfx: %s\n", message);
	}
}

static void* glProc(const char* name)
{
	return (void*) hw.get_proc_address(name);
}

static void gpuStop(void)
{
	vdp1GlShutdown();
	if (gpu) {
		gfxDestroy(gpu);
	}
	gpu = NULL;
}

// The renderer on the device the frontend's context gave, or why there's none.
static void gpuStart(GfxDevice* device, const char* error)
{
	gpu = device;
	char why[256] = "";
	if (!device || !vdp1GlInit(device, glScale, why, sizeof(why))) {
		struct retro_log_callback log;
		if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) && log.log) {
			log.log(RETRO_LOG_ERROR, "arqSAT: GPU renderer: %s; the software renderer's picture is shown\n", device ? why : error);
		}
		return;
	}
	VDP1_GpuSync();
}

static void glReset(void)
{
	char error[256] = "";
	gpuStop();
	struct GfxGlOptions const options = { .getProcAddress = glProc, .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL };
	gpuStart(gfxGlCreate(&options, error, sizeof(error)), error);
}

static void vulkanReset(void)
{
	char error[256] = "the frontend's Vulkan interface is missing or of another version";
	gpuStop();
	vulkan = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*) &vulkan) || !vulkan ||
	    vulkan->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN || vulkan->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) {
		vulkan = NULL;
		gpuStart(NULL, error);
		return;
	}
	struct GfxVkOptions const options = { .log = gfxSaid, .cacheDirectory = cacheDir[0] ? cacheDir : NULL };
	gpuStart(gfxVkCreateLibretro(vulkan, &options, error, sizeof(error)), error);
}

static void contextDestroy(void)
{
	gpuStop();
	vulkan = NULL;
}

static void cacheFolder(void)
{
	const char* system = NULL;
	cacheDir[0] = 0;
	if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) && system) {
		snprintf(cacheDir, sizeof(cacheDir), "%s/arqSAT", system);
		mkdir(cacheDir, 0755);
		snprintf(cacheDir, sizeof(cacheDir), "%s/arqSAT/cache", system);
		mkdir(cacheDir, 0755);
	}
}

// A context like the frontend's: GLES 3.0, or a 3.3 core profile (both run gfx's GLSL).
static bool askContext(void)
{
	cacheFolder();
	unsigned preferred = RETRO_HW_CONTEXT_NONE;
	environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
	const bool core = preferred == RETRO_HW_CONTEXT_OPENGL_CORE || preferred == RETRO_HW_CONTEXT_OPENGL;
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGL_CORE : RETRO_HW_CONTEXT_OPENGLES3;
	hw.version_major = 3;
	hw.version_minor = core ? 3 : 0;
	hw.context_reset = glReset;
	hw.context_destroy = contextDestroy;
	hw.bottom_left_origin = true;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = core ? RETRO_HW_CONTEXT_OPENGLES3 : RETRO_HW_CONTEXT_OPENGL_CORE;
	hw.version_minor = core ? 0 : 3;
	if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		return true;
	}
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	return false;
}

// The frontend's Vulkan device. Where the frontend lets the core have a say in making it, gfx asks for what it
// draws better with.
static bool askVulkan(void)
{
	cacheFolder();
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = RETRO_HW_CONTEXT_VULKAN;
	hw.version_major = VK_API_VERSION_1_0;
	hw.context_reset = vulkanReset;
	hw.context_destroy = contextDestroy;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		hw.context_type = RETRO_HW_CONTEXT_NONE;
		return false;
	}
	struct retro_hw_render_context_negotiation_interface support = { RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN, 0 };
	if (environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support) && support.interface_version >= 2) {
		static const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "arqSAT", 1, "arqSAT", 1, VK_API_VERSION_1_1 };
		environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*) gfxVkNegotiation(&app));
	}
	return true;
}

// The frontend's picture for this frame, w x h: with GL its frame buffer, drawn bottom row first as GL shows it;
// with Vulkan the image set_image hands over (pictureGiven).
static GfxTexture* pictureTarget(int w, int h)
{
	if (!gpu) {
		return NULL;
	}
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		return gfxVkPicture(gpu, w, h, GFX_FORMAT_RGBA8);
	}
	return gfxGlScreen(gpu, (unsigned) hw.get_current_framebuffer(), w, h);
}

static void pictureGiven(GfxTexture* picture)
{
	if (hw.context_type == RETRO_HW_CONTEXT_VULKAN) {
		gfxVkShow(gpu, picture);
	} else {
		gfxGlPresent(gpu);
	}
}

bool retro_load_game(const struct retro_game_info* info)
{
	if (!info || !info->path) {
		return false;
	}
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	snprintf(gamePath, sizeof(gamePath), "%s", info->path);
	snprintf(imagePath, sizeof(imagePath), "%s", info->path);
	if (archiveIs(info->path)) {
		const char* where = option("arq_sat_archives");
		enum ArchiveMode mode = !where || !strcmp(where, "In Place") ? ARCHIVE_IN_PLACE : !strcmp(where, "RAM, compressed") ? ARCHIVE_RAM_COMPRESSED :
		                        !strcmp(where, "Storage") ? ARCHIVE_STORAGE : ARCHIVE_RAM;
		const char* folder = NULL;
		if (mode == ARCHIVE_STORAGE && (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder)) {
			folder = NULL;
		}
		char text[512];
		archive = archiveOpen(info->path, mode, folder, text, sizeof(text));
		if (archive) {
			snprintf(imagePath, sizeof(imagePath), "%s", archiveImage(archive));
			archiveDescribe(archive, text, sizeof(text));
		}
		struct retro_message message = { text, 600 };
		environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
		log_cb(archive ? RETRO_LOG_INFO : RETRO_LOG_ERROR, "arqSAT: %s\n", text);
		if (!archive) {
			return false;
		}
	}
	discs = hasExtension(imagePath, ".m3u") ? discCount(imagePath) : 1;
	discIndex = 0;
	disc = discOpenIndex(imagePath, 0);
	if (!disc) {
		log_cb(RETRO_LOG_ERROR, "arqSAT: can't read %s\n", info->path);
		archiveClose(archive);
		archive = NULL;
		return false;
	}
	satIdentify(disc, &game);
	log_cb(RETRO_LOG_INFO, "arqSAT: product %s, areas %s\n", game.sgid, game.sgarea);

	unsigned area = game.saturn ? game.area : SMPC_AREA_NA;
	const char* region = option("arq_sat_region");
	if (region && !strcmp(region, "Japan")) {
		area = SMPC_AREA_JP;
	} else if (region && !strcmp(region, "North America")) {
		area = SMPC_AREA_NA;
	} else if (region && !strcmp(region, "Europe")) {
		area = SMPC_AREA_EU_PAL;
	}
	pal = (area & SMPC_AREA__PAL_MASK) != 0;

	// Japan and Asia: the Japanese BIOS; elsewhere the North American/European one.
	const bool jpBios = area == SMPC_AREA_JP || area == SMPC_AREA_ASIA_NTSC || area == SMPC_AREA_ASIA_PAL || area == SMPC_AREA_KR;
	static const char* const jpNames[] = { "sega_101.bin", "sega_100.bin", "sega1003.bin", NULL };
	static const char* const usNames[] = { "mpr-17933.bin", "sega_100a.bin", NULL };
	size_t biosSize = 0;
	uint8_t* bios = NULL;
	for (const char* const* n = jpBios ? jpNames : usNames; *n && !bios; n++) {
		bios = readSystemFile(*n, &biosSize);
		if (bios && biosSize != 524288) {
			free(bios);
			bios = NULL;
		}
	}
	if (!bios) {
		log_cb(RETRO_LOG_ERROR, "arqSAT: no BIOS in the system folder (%s)\n", jpBios ? "sega_101.bin" : "mpr-17933.bin");
		return false;
	}

	int cart = game.cartKnown ? game.cartType : CART_BACKUP_MEM;
	const char* c = option("arq_sat_cart");
	if (c && !strcmp(c, "None")) {
		cart = CART_NONE;
	} else if (c && !strcmp(c, "Backup Memory")) {
		cart = CART_BACKUP_MEM;
	} else if (c && !strcmp(c, "1 MB RAM")) {
		cart = CART_EXTRAM_1M;
	} else if (c && !strcmp(c, "4 MB RAM")) {
		cart = CART_EXTRAM_4M;
	}
	size_t romSize = 0;
	uint8_t* rom = NULL;
	if (cart == CART_ROM_18811 || cart == CART_ROM_19367) {
		const char* name = cart == CART_ROM_18811 ? "mpr-18811-mx.ic1" : "mpr-19367-mx.ic1";
		rom = readSystemFile(name, &romSize);
		if (!rom) {
			log_cb(RETRO_LOG_ERROR, "arqSAT: this disc needs its ROM cartridge, %s, in the system folder\n", name);
			free(bios);
			return false;
		}
	}
	satMode = satModeNamed(option("arq_sat_mode"));
	const bool ok = satInit(bios, biosSize, area, cart, rom, romSize, game.hacks);
	free(bios);
	free(rom);
	if (!ok) {
		return false;
	}
	static const char* const languages[] = { "English", "German", "French", "Spanish", "Italian", "Japanese" };
	uint8_t lang = 0;
	const char* l = option("arq_sat_language");
	for (uint8_t i = 0; l && i < 6; i++) {
		if (!strcmp(l, languages[i])) {
			lang = i;
		}
	}
	time_t now = time(NULL);
	struct tm ht;
	localtime_r(&now, &ht);
	SMPC_SetRTC(&ht, lang);
	trayOpen = false;
	CDB_SetDisc(false, disc);
	cartBackupPath();
	cartBackupLoad();
	applyVideoOptions();
	// The picture's buffers, for the OpenGL renderer's resolution when the frontend gives a context.
	glScale = 1;
	hw.context_type = RETRO_HW_CONTEXT_NONE;
	if (optionOn("arq_sat_renderer", "OpenGL") || optionOn("arq_sat_renderer", "Vulkan")) {
		const char* r = option("arq_sat_resolution");
		glScale = r ? atoi(r) : 2;
		glScale = glScale < 1 ? 1 : glScale > 4 ? 4 : glScale;
		const bool got = optionOn("arq_sat_renderer", "Vulkan") && askVulkan();
		if (!got && !(optionOn("arq_sat_renderer", "OpenGL") && askContext())) {
			glScale = 1;
		}
	}
	// The VDP2's mixing: on the GPU from 3x up, where mixing that many pixels on the CPU costs more than
	// the GPU's pass does (ARQ_SAT_GPUMIX=1 or 0 says which, for testing).
	{
		const char* const mix = getenv("ARQ_SAT_GPUMIX");
		VDP2REND_SetCompose(hw.context_type != RETRO_HW_CONTEXT_NONE && (mix ? atoi(mix) != 0 : glScale >= 3));
	}
	{
	}
	free(pixels);
	free(out);
	free(lineWidths);
	pixels = calloc((size_t) 704 * 576 * glScale * glScale, sizeof(uint32_t));
	out = calloc((size_t) 704 * 576 * glScale * glScale, sizeof(uint32_t));
	lineWidths = calloc((size_t) 576 * glScale, sizeof(int32_t));
	lastW = lastH = 0;
	loaded = true;
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num)
{
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void)
{
	if (!loaded) {
		return;
	}
	cartBackupSave();
	SOUND_Close();
	VDP1_Close();
	discClose(disc);
	disc = NULL;
	archiveClose(archive);
	archive = NULL;
	loaded = false;
}

unsigned retro_get_region(void)
{
	return pal ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

// The pad's buttons in SMPC_SetPad's order (Z, Y, X, R, Up, Down, Left, Right, B, C, A, Start, -, -,
// -, L), laid out as Beetle Saturn lays them out.
static uint16_t readPad(unsigned port)
{
	static const unsigned ids[16] = {
		RETRO_DEVICE_ID_JOYPAD_L, RETRO_DEVICE_ID_JOYPAD_X, RETRO_DEVICE_ID_JOYPAD_Y, RETRO_DEVICE_ID_JOYPAD_R2,
		RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT,
		RETRO_DEVICE_ID_JOYPAD_A, RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_START,
		~0u, ~0u, ~0u, RETRO_DEVICE_ID_JOYPAD_L2,
	};
	uint16_t buttons = 0;
	for (int i = 0; i < 16; i++) {
		if (ids[i] != ~0u && input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, ids[i])) {
			buttons |= 1 << i;
		}
	}
	return buttons;
}

// The lines of the displayed rectangle at one width (the widest; narrower ones stretched).
// (copy false: only its size.)
static void picture(const struct SatFrame* f, int* w, int* h, bool copy)
{
	int width = 0;
	for (int y = f->y; y < f->y + f->h; y++) {
		width = MAX(width, f->lineWidths[y]);
	}
	if (width <= 4) {
		width = 330;
	}
	*w = width;
	*h = f->h;
	if (!copy) {
		return;
	}
	for (int y = 0; y < f->h; y++) {
		const uint32_t* src = f->pixels + (f->y + y) * f->pitch + f->x;
		uint32_t* dst = out + y * width;
		const int lw = f->lineWidths[f->y + y];
		if (lw == width) {
			memcpy(dst, src, width * sizeof(uint32_t));
		} else if (lw > 4) {
			for (int x = 0; x < width; x++) {
				dst[x] = src[x * lw / width];
			}
		} else {
			memset(dst, 0, width * sizeof(uint32_t));
		}
	}
	*w = width;
	*h = f->h;
}

void retro_run(void)
{
	bool updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		applyVideoOptions();
	}
	input_poll_cb();
	SMPC_SetPad(0, readPad(0));
	SMPC_SetPad(1, readPad(1));
	// (The larger picture only while the GPU's VDP1 is up; the buffers are sized for it either way.)
	const int scale = vdp1GlOn() ? vdp1GlScale() : 1;
	struct SatFrame f = { pixels, 704 * scale, lineWidths, 0, 0, 0, 0, sound, 4096, 0, false, false, scale };
	// (The frontend has drawn in its GL context since the last frame, and the VDP1 draws during it.)
	if (gpu && hw.context_type != RETRO_HW_CONTEXT_VULKAN) {
		gfxGlForget(gpu);
	}
	satEmulateFrame(&f);
	// Which of its lines the GPU mixes (all of them, most often: then nothing is copied or uploaded).
	const struct Vdp2Compose* const comp = hw.context_type != RETRO_HW_CONTEXT_NONE && vdp1GlOn() ? VDP2REND_Compose() : NULL;
	bool onCpu = !comp, onGpu = false;
	for (int line = f.y / scale; comp && line < (f.y + f.h) / scale; line++) {
		if (line < COMPOSE_LINES && comp->kind[line] == 1) {
			onGpu = true;
		} else {
			onCpu = true;
		}
	}
	int w, h;
	picture(&f, &w, &h, onCpu);
	if (w != lastW || h != lastH) {
		struct retro_game_geometry g = { w, h, 704 * glScale, 576 * glScale, 352.0f / (pal ? 256.0f : 240.0f) * 6.0f / 7.0f * (pal ? 288.0f : 240.0f) / ((f.interlaced ? h / 2 : h) / scale) };
		environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &g);
		lastW = w;
		lastH = h;
	}
	// Into the frontend's picture: the lines mixed on the CPU first, then the GPU's lines over them.
	GfxTexture* const target = hw.context_type != RETRO_HW_CONTEXT_NONE ? pictureTarget(w, h) : NULL;
	if (target && vdp1GlOn()) {
		if (onCpu) {
			vdp1GlShow(out, w, h, target);
		}
		if (onGpu) {
			vdp2GlCompose(comp, w, h, target, onCpu);
		}
		pictureGiven(target);
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, w, h, 0);
	} else if (target && vdp1GlShow(out, w, h, target)) {
		pictureGiven(target);
		video_cb(RETRO_HW_FRAME_BUFFER_VALID, w, h, 0);
	} else {
		video_cb(out, w, h, w * sizeof(uint32_t));
	}
	if (f.soundFrames > 0) {
		audio_batch_cb(sound, f.soundFrames);
	}
	// The cartridge's backup memory written out a few seconds after it last changed.
	if (CART_GetClearNVDirty()) {
		cartFlushCountdown = 180;
	} else if (cartFlushCountdown && !--cartFlushCountdown) {
		cartBackupSave();
	}
}

void retro_reset(void)
{
	SS_Reset(false);
}

// Save states: the machine's whole state (its size is the same every time).
size_t retro_serialize_size(void)
{
	if (!loaded) {
		return 0;
	}
	struct StateMem sm = { NULL, 0, 0, false };
	satStateAction(&sm, false);
	return sm.pos;
}

bool retro_serialize(void* data, size_t size)
{
	struct StateMem sm = { data, size, 0, false };
	return loaded && satStateAction(&sm, false);
}

bool retro_unserialize(const void* data, size_t size)
{
	struct StateMem sm = { (uint8_t*) data, size, 0, false };
	if (!loaded || !satStateAction(&sm, true)) {
		return false;
	}
	VDP1_GpuSync();
	return true;
}

void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char* code) { (void) index, (void) enabled, (void) code; }

// The console's own backup memory as the frontend's save file; work RAM for achievements.
void* retro_get_memory_data(unsigned id)
{
	switch (id) {
	case RETRO_MEMORY_SAVE_RAM:
		return BackupRAM;
	case RETRO_MEMORY_SYSTEM_RAM:
		return WorkRAMH;
	}
	return NULL;
}

size_t retro_get_memory_size(unsigned id)
{
	switch (id) {
	case RETRO_MEMORY_SAVE_RAM:
		return sizeof(BackupRAM);
	case RETRO_MEMORY_SYSTEM_RAM:
		return sizeof(WorkRAMH);
	}
	return 0;
}
