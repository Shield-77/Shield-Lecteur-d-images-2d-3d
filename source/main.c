#include <3ds.h>
#include "../include/app_wifi_guard.h"
#include <stdio.h>
#include <jpeglib.h>
#include <png.h>
#include <dirent.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define TOP_WIDTH 400
#define TOP_HEIGHT 240
#define MAX_STEREO_SHIFT 6
#define IMAGE_MAX_WIDTH 360
#define IMAGE_BUFFER_MAX_WIDTH 1440
#define IMAGE_BUFFER_MAX_HEIGHT 960
#define MAX_DECODE_DIMENSION 16384
#define MAX_ENTRIES 256
#define DIRECTORY_CACHE_LIMIT 128
#define DIRECTORY_CACHE_BUDGET (8U * 1024U * 1024U)
#define DIRECTORY_PROBE_LIMIT 512
#define NAME_SIZE 256
#define PATH_SIZE 512
#define GUIDE_FLAG_PATH "sdmc:/3ds/ShieldPhoto/guide_seen.dat"

typedef struct {
    struct jpeg_error_mgr base;
    jmp_buf jump;
} JpegError;

typedef struct {
    char name[NAME_SIZE];
    bool directory;
    long long modified;
} ImageEntry;

typedef struct {
    ImageEntry *entries;
    unsigned entry_count, selection, image_count;
    char directory[PATH_SIZE];
    char image_path[PATH_SIZE];
    char status[96];
} BrowserSnapshot;

typedef struct {
    char path[PATH_SIZE];
    bool contains_image;
} DirectoryProbe;

typedef struct {
    unsigned src_w, src_h, dst_w, dst_h;
    unsigned active_y, rows_in_band;
    u8 *output;
    u32 *row_sum;
} Resampler;

typedef struct {
    u8 *pixels;
    unsigned width, height;
} ImageLevel;

typedef struct {
    unsigned first, second, fraction;
} SampleAxis;

typedef struct {
    SampleAxis sample;
    size_t left_column, right_column;
    bool left_visible, right_visible;
} RenderColumn;

static PrintConsole bottom_console;
static ImageEntry entries[MAX_ENTRIES];
static unsigned entry_count, selection, image_count;
static char current_dir[PATH_SIZE] = "sdmc:/";
static char current_path[PATH_SIZE];
static char status_text[96] = "Choisis un dossier ou une image.";
static BrowserSnapshot directory_cache[DIRECTORY_CACHE_LIMIT];
static unsigned directory_cache_count;
static BrowserSnapshot root_directory_cache;
// Reserve the root listing so it remains available even if malloc later fails.
static ImageEntry root_directory_entries[MAX_ENTRIES];
static bool root_directory_cached;
static size_t directory_cache_bytes = sizeof(directory_cache) +
    sizeof(root_directory_cache) + sizeof(root_directory_entries);
static DirectoryProbe directory_probes[DIRECTORY_PROBE_LIMIT];
static unsigned directory_probe_count;
static unsigned image_width, image_height, shown_width, shown_height;
static bool viewing_image;
static bool guide_active;
static u8 *current_image_pixels;
static unsigned current_image_w, current_image_h;
static ImageLevel image_levels[2];
static unsigned zoom_percent = 100;
static unsigned rotation_quadrants;
static int pan_offset_x, pan_offset_y;
static int pan_remainder_x, pan_remainder_y;
static int brightness_level = 3;
static int brightness_on_launch = 3;
static u8 backlight_config[2] = {0, 3};
static bool cfgu_service_ready, backlight_config_valid;
static bool lcd_ready, brightness_changed;
static u8 console_model = 0xFF;
static bool stereo_supported, stereo_active;
static int stereo_shift;
static AppWifiGuard wifi_guard;
static bool top_frame_dirty, bottom_frame_dirty;
static bool battery_service_ready;
static int battery_percent = -1, battery_temperature_c = -1;
static u64 battery_last_update;

static bool render_current_image(void);
static void clear_top(void);
static void draw_loading_screen(void);
static void restore_top_after_loading(void);

static void present_frame(void) {
    // Swap a completed top frame only. An idle loop must not alternate the
    // last photo with an old guide/loading/empty framebuffer.
    if (top_frame_dirty || bottom_frame_dirty) gfxFlushBuffers();
    if (top_frame_dirty) {
        gfxScreenSwapBuffers(GFX_TOP, stereo_active);
        top_frame_dirty = false;
    }
    if (bottom_frame_dirty) {
        gfxScreenSwapBuffers(GFX_BOTTOM, false);
        bottom_frame_dirty = false;
    }
    gspWaitForVBlank();
}

static void print_safe_name(const char *name, size_t max_chars) {
    size_t shown = 0;
    const unsigned char *p = (const unsigned char *)name;
    while (*p && shown < max_chars) {
        if (*p < 0x20 || *p >= 0x80) {
            putchar('?');
            if ((*p & 0xE0) == 0xC0 && p[1]) p += 2;
            else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) p += 3;
            else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) p += 4;
            else p++;
        } else {
            putchar(*p++);
        }
        shown++;
    }
    if (*p) printf("...");
}

static void jpeg_fail(j_common_ptr common) {
    JpegError *error = (JpegError *)common->err;
    longjmp(error->jump, 1);
}

static bool has_image_extension(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    char ext[8] = {0};
    size_t n = strlen(dot);
    if (n >= sizeof(ext)) return false;
    for (size_t i = 0; i <= n; i++) {
        char c = dot[i];
        ext[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
    }
    return !strcmp(ext, ".jpg") || !strcmp(ext, ".jpeg") || !strcmp(ext, ".png");
}

static bool has_readable_image(const char *path, const char *name) {
    if (!has_image_extension(name)) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    u8 signature[8] = {0};
    size_t n = fread(signature, 1, sizeof(signature), file);
    fclose(file);
    const char *dot = strrchr(name, '.');
    if (dot && !strcasecmp(dot, ".png"))
        return n == sizeof(signature) && png_sig_cmp(signature, 0, sizeof(signature)) == 0;
    return n >= 3 && signature[0] == 0xFF && signature[1] == 0xD8 && signature[2] == 0xFF;
}

static void join_path(char *out, size_t capacity, const char *directory, const char *name) {
    size_t len = strlen(directory);
    size_t name_len = strlen(name);
    bool separator = len && directory[len - 1] != '/';
    size_t needed = len + (separator ? 1 : 0) + name_len + 1;
    if (needed > capacity) { if (capacity) out[0] = '\0'; return; }
    memmove(out, directory, len);
    size_t at = len;
    if (separator) out[at++] = '/';
    memmove(out + at, name, name_len);
    out[at + name_len] = '\0';
}

static void remember_directory_probe(const char *path, bool contains_image) {
    if (directory_probe_count == DIRECTORY_PROBE_LIMIT) return;
    DirectoryProbe *probe = &directory_probes[directory_probe_count++];
    strcpy(probe->path, path);
    probe->contains_image = contains_image;
}

static bool directory_contains_image(const char *path, unsigned depth, unsigned *budget,
                                     bool *complete) {
    *complete = true;
    for (unsigned i = 0; i < directory_probe_count; i++) {
        if (!strcmp(directory_probes[i].path, path))
            return directory_probes[i].contains_image;
    }
    if (!depth || !*budget) { *complete = false; return false; }
    (*budget)--;
    DIR *dir = opendir(path);
    if (!dir) { *complete = false; return false; }
    bool found = false;
    struct dirent *item;
    while (!found && (item = readdir(dir)) != NULL) {
        if (!*budget) { *complete = false; break; }
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        unsigned char type = item->d_type;
        bool image_file = has_image_extension(item->d_name);
        if (type != DT_DIR && type != DT_UNKNOWN &&
            (type != DT_REG || !image_file)) continue;
        char child[PATH_SIZE];
        join_path(child, sizeof(child), path, item->d_name);
        if (!child[0]) { *complete = false; continue; }
        if (type == DT_UNKNOWN) {
            struct stat info;
            if (stat(child, &info) != 0) { *complete = false; continue; }
            type = S_ISDIR(info.st_mode) ? DT_DIR :
                   S_ISREG(info.st_mode) ? DT_REG : DT_UNKNOWN;
        }
        if (type == DT_DIR) {
            bool child_complete;
            found = directory_contains_image(child, depth - 1, budget, &child_complete);
            if (!child_complete) *complete = false;
        }
        else if (type == DT_REG && image_file && has_readable_image(child, item->d_name))
            found = true;
    }
    closedir(dir);
    if (!found && !*budget) *complete = false;
    if (found) *complete = true;
    if (*complete) remember_directory_probe(path, found);
    return found;
}

static int compare_entries(const void *left, const void *right) {
    const ImageEntry *a = (const ImageEntry *)left;
    const ImageEntry *b = (const ImageEntry *)right;
    if (a->directory != b->directory) return a->directory ? -1 : 1;
    if (!a->directory && a->modified != b->modified)
        return a->modified > b->modified ? -1 : 1;
    return strcasecmp(a->name, b->name);
}

static bool scan_directory(void) {
    char scan_status[sizeof(status_text)];
    memcpy(scan_status, status_text, sizeof(scan_status));
    draw_loading_screen();
    DIR *directory = opendir(current_dir);
    if (!directory) {
        restore_top_after_loading();
        snprintf(status_text, sizeof(status_text), "Dossier inaccessible.");
        entry_count = image_count = 0;
        return false;
    }

    entry_count = image_count = 0;
    struct dirent *item;
    while ((item = readdir(directory)) != NULL && entry_count < MAX_ENTRIES) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        size_t name_length = strlen(item->d_name);
        if (name_length >= NAME_SIZE) continue;
        unsigned char type = item->d_type;
        bool image_file = has_image_extension(item->d_name);
        if (type != DT_DIR && type != DT_UNKNOWN &&
            (type != DT_REG || !image_file)) continue;
        char path[PATH_SIZE];
        join_path(path, sizeof(path), current_dir, item->d_name);
        if (!path[0]) continue;
        struct stat info;
        bool have_info = false;
        if (type == DT_UNKNOWN) {
            if (stat(path, &info) != 0) continue;
            have_info = true;
            type = S_ISDIR(info.st_mode) ? DT_DIR :
                   S_ISREG(info.st_mode) ? DT_REG : DT_UNKNOWN;
        }
        bool is_dir = type == DT_DIR;
        long long modified = 0;
        if (is_dir) {
            unsigned budget = 512;
            bool complete;
            if (!directory_contains_image(path, 6, &budget, &complete)) continue;
        } else {
            if (type != DT_REG || !image_file || !has_readable_image(path, item->d_name))
                continue;
            if (have_info || stat(path, &info) == 0) modified = (long long)info.st_mtime;
        }
        memcpy(entries[entry_count].name, item->d_name, name_length + 1);
        entries[entry_count].directory = is_dir;
        entries[entry_count].modified = modified;
        if (!is_dir) image_count++;
        entry_count++;
    }
    closedir(directory);
    qsort(entries, entry_count, sizeof(entries[0]), compare_entries);
    if (selection >= entry_count) selection = entry_count ? entry_count - 1 : 0;
    restore_top_after_loading();
    memcpy(status_text, scan_status, sizeof(status_text));
    return true;
}

static bool is_sd_root(const char *path) {
    return !strcmp(path, "sdmc:/") || !strcmp(path, "sdmc:");
}

static BrowserSnapshot *find_browser_cache(const char *path) {
    if (is_sd_root(path)) return root_directory_cached ? &root_directory_cache : NULL;
    for (unsigned i = 0; i < directory_cache_count; i++) {
        if (!strcmp(directory_cache[i].directory, path)) return &directory_cache[i];
    }
    return NULL;
}

static void clear_browser_cache(void) {
    for (unsigned i = 0; i < directory_cache_count; i++) {
        free(directory_cache[i].entries);
        directory_cache[i].entries = NULL;
    }
    directory_cache_count = 0;
    root_directory_cached = false;
    directory_probe_count = 0;
    directory_cache_bytes = sizeof(directory_cache) + sizeof(root_directory_cache) +
                            sizeof(root_directory_entries);
}

static void save_browser_cache(void) {
    BrowserSnapshot *snapshot = find_browser_cache(current_dir);
    if (!snapshot) {
        if (is_sd_root(current_dir)) {
            snapshot = &root_directory_cache;
            snapshot->entries = root_directory_entries;
            root_directory_cached = true;
        } else {
            size_t bytes = entry_count * sizeof(entries[0]);
            if (directory_cache_count == DIRECTORY_CACHE_LIMIT ||
                bytes > DIRECTORY_CACHE_BUDGET - directory_cache_bytes) return;
            ImageEntry *saved = bytes ? malloc(bytes) : NULL;
            if (bytes && !saved) return;
            snapshot = &directory_cache[directory_cache_count++];
            snapshot->entries = saved;
            directory_cache_bytes += bytes;
        }
        if (entry_count)
            memcpy(snapshot->entries, entries, entry_count * sizeof(entries[0]));
        snapshot->entry_count = entry_count;
        snapshot->image_count = image_count;
        strcpy(snapshot->directory, current_dir);
    }
    // Cached listings never rescan during this session; retain their latest UI state.
    snapshot->selection = selection;
    strcpy(snapshot->image_path, current_path);
    memcpy(snapshot->status, status_text, sizeof(snapshot->status));
}

static bool restore_browser_cache(void) {
    BrowserSnapshot *snapshot = find_browser_cache(current_dir);
    if (!snapshot) return false;
    if (snapshot->entry_count)
        memcpy(entries, snapshot->entries, snapshot->entry_count * sizeof(entries[0]));
    entry_count = snapshot->entry_count;
    selection = snapshot->selection;
    image_count = snapshot->image_count;
    strcpy(current_path, snapshot->image_path);
    memcpy(status_text, snapshot->status, sizeof(status_text));
    return true;
}

static bool fit_to_box(unsigned width, unsigned height, unsigned max_width, unsigned max_height,
                       unsigned *fit_width, unsigned *fit_height) {
    if (!width || !height || width > MAX_DECODE_DIMENSION || height > MAX_DECODE_DIMENSION)
        return false;
    if ((u64)width * max_height > (u64)height * max_width) {
        *fit_width = max_width;
        *fit_height = (unsigned)((u64)height * max_width / width);
    } else {
        *fit_height = max_height;
        *fit_width = (unsigned)((u64)width * max_height / height);
    }
    if (!*fit_width) *fit_width = 1;
    if (!*fit_height) *fit_height = 1;
    return true;
}

static bool fit_dimensions(unsigned width, unsigned height,
                           unsigned *fit_width, unsigned *fit_height) {
    // Keep small files at their native resolution. Enlarging them here with
    // nearest-neighbour replication permanently bakes blocks into the zoom.
    if (width && height && width <= IMAGE_BUFFER_MAX_WIDTH &&
        height <= IMAGE_BUFFER_MAX_HEIGHT) {
        *fit_width = width;
        *fit_height = height;
        return true;
    }
    return fit_to_box(width, height, IMAGE_BUFFER_MAX_WIDTH, IMAGE_BUFFER_MAX_HEIGHT,
                      fit_width, fit_height);
}

static bool fit_display_dimensions(unsigned width, unsigned height,
                                   unsigned *fit_width, unsigned *fit_height) {
    return fit_to_box(width, height, IMAGE_MAX_WIDTH, TOP_HEIGHT, fit_width, fit_height);
}

static bool resampler_init(Resampler *scale, unsigned src_w, unsigned src_h,
                           unsigned dst_w, unsigned dst_h) {
    memset(scale, 0, sizeof(*scale));
    scale->src_w = src_w; scale->src_h = src_h;
    scale->dst_w = dst_w; scale->dst_h = dst_h;
    scale->output = (u8 *)malloc((size_t)dst_w * dst_h * 3);
    scale->row_sum = (u32 *)calloc((size_t)dst_w * 3, sizeof(u32));
    if (!scale->output || !scale->row_sum) {
        free(scale->output); free(scale->row_sum);
        memset(scale, 0, sizeof(*scale));
        return false;
    }
    return true;
}

static void resampler_store_row(Resampler *scale) {
    if (!scale->rows_in_band) return;
    u8 *dst = scale->output + (size_t)scale->active_y * scale->dst_w * 3;
    for (unsigned i = 0; i < scale->dst_w * 3; i++)
        dst[i] = (u8)(scale->row_sum[i] / scale->rows_in_band);
    memset(scale->row_sum, 0, (size_t)scale->dst_w * 3 * sizeof(u32));
    scale->rows_in_band = 0;
}

static void resampler_horizontal(const Resampler *scale, const u8 *src,
                                 unsigned channels, u8 *dst) {
    for (unsigned x = 0; x < scale->dst_w; x++) {
        if (scale->src_w >= scale->dst_w) {
            unsigned x0 = (unsigned)((u64)x * scale->src_w / scale->dst_w);
            unsigned x1 = (unsigned)((u64)(x + 1) * scale->src_w / scale->dst_w);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > scale->src_w) x1 = scale->src_w;
            unsigned count = x1 - x0;
            u32 sums[3] = {0, 0, 0};
            for (unsigned sx = x0; sx < x1; sx++) {
                const u8 *p = src + (size_t)sx * channels;
                unsigned alpha = channels == 4 ? p[3] : 255;
                for (unsigned c = 0; c < 3; c++) sums[c] += (p[c] * alpha) / 255;
            }
            for (unsigned c = 0; c < 3; c++) dst[x * 3 + c] = (u8)(sums[c] / count);
        } else {
            unsigned sx = (unsigned)((u64)x * scale->src_w / scale->dst_w);
            const u8 *p = src + (size_t)sx * channels;
            unsigned alpha = channels == 4 ? p[3] : 255;
            for (unsigned c = 0; c < 3; c++) dst[x * 3 + c] = (u8)((p[c] * alpha) / 255);
        }
    }
}

static void resampler_push_row(Resampler *scale, const u8 *src,
                               unsigned src_y, unsigned channels, u8 *temporary) {
    resampler_horizontal(scale, src, channels, temporary);
    if (scale->src_h >= scale->dst_h) {
        unsigned dst_y = (unsigned)((u64)src_y * scale->dst_h / scale->src_h);
        if (scale->rows_in_band && dst_y != scale->active_y) resampler_store_row(scale);
        scale->active_y = dst_y;
        for (unsigned i = 0; i < scale->dst_w * 3; i++) scale->row_sum[i] += temporary[i];
        scale->rows_in_band++;
        if (src_y + 1 == scale->src_h) resampler_store_row(scale);
    } else {
        unsigned first = (unsigned)((u64)src_y * scale->dst_h / scale->src_h);
        unsigned end = (unsigned)((u64)(src_y + 1) * scale->dst_h / scale->src_h);
        if (end <= first) end = first + 1;
        if (end > scale->dst_h) end = scale->dst_h;
        for (unsigned y = first; y < end; y++)
            memcpy(scale->output + (size_t)y * scale->dst_w * 3,
                   temporary, (size_t)scale->dst_w * 3);
    }
}

static void free_image_levels(void) {
    for (unsigned i = 0; i < 2; i++) {
        free(image_levels[i].pixels);
        memset(&image_levels[i], 0, sizeof(image_levels[i]));
    }
}

static void build_image_levels(void) {
    const u8 *source = current_image_pixels;
    unsigned width = current_image_w, height = current_image_h;
    for (unsigned level = 0; level < 2; level++) {
        if (width <= IMAGE_MAX_WIDTH && height <= TOP_HEIGHT) break;
        unsigned next_w = (width + 1) / 2, next_h = (height + 1) / 2;
        u8 *pixels = malloc((size_t)next_w * next_h * 3);
        if (!pixels) break; // Full-resolution rendering remains available.
        for (unsigned y = 0; y < next_h; y++) {
            unsigned y0 = y * 2, y1 = y0 + 1 < height ? y0 + 1 : y0;
            for (unsigned x = 0; x < next_w; x++) {
                unsigned x0 = x * 2, x1 = x0 + 1 < width ? x0 + 1 : x0;
                const u8 *a = source + ((size_t)y0 * width + x0) * 3;
                const u8 *b = source + ((size_t)y0 * width + x1) * 3;
                const u8 *c = source + ((size_t)y1 * width + x0) * 3;
                const u8 *d = source + ((size_t)y1 * width + x1) * 3;
                u8 *out = pixels + ((size_t)y * next_w + x) * 3;
                for (unsigned channel = 0; channel < 3; channel++)
                    out[channel] = (u8)((a[channel] + b[channel] +
                                        c[channel] + d[channel] + 2) / 4);
            }
        }
        image_levels[level] = (ImageLevel){ pixels, next_w, next_h };
        source = pixels;
        width = next_w;
        height = next_h;
    }
}

static bool resampler_show(Resampler *scale) {
    free_image_levels();
    free(current_image_pixels);
    current_image_pixels = scale->output;
    scale->output = NULL;
    current_image_w = scale->dst_w;
    current_image_h = scale->dst_h;
    zoom_percent = 100;
    rotation_quadrants = 0;
    pan_offset_x = pan_offset_y = 0;
    pan_remainder_x = pan_remainder_y = 0;
    build_image_levels();
    return render_current_image();
}

static void resampler_destroy(Resampler *scale) {
    free(scale->output);
    free(scale->row_sum);
    memset(scale, 0, sizeof(*scale));
}

static void clear_top(void) {
    u8 *framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    if (framebuffer) memset(framebuffer, 0, TOP_WIDTH * TOP_HEIGHT * 3);
    if (stereo_active) {
        framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL);
        if (framebuffer) memset(framebuffer, 0, TOP_WIDTH * TOP_HEIGHT * 3);
    }
    top_frame_dirty = true;
}

static size_t top_pixel_offset(unsigned x, unsigned y) {
    // The 3DS framebuffer stores columns from bottom to top. Screen x stays
    // left-to-right; reversing it as well mirrors photos and guide text.
    return ((size_t)x * TOP_HEIGHT + (TOP_HEIGHT - 1 - y)) * 3;
}

static bool update_stereo_state(void) {
    float slider = 0.0f;
    if (stereo_supported && viewing_image && !guide_active)
        slider = osGet3DSliderState();
    if (slider < 0.0f) slider = 0.0f;
    if (slider > 1.0f) slider = 1.0f;
    bool next_active = slider > (stereo_active ? 0.005f : 0.025f);
    float desired_shift = slider * MAX_STEREO_SHIFT;
    int next_shift = next_active ? (int)(desired_shift + 0.5f) : 0;
    // A little hysteresis avoids repeated redraws when the physical slider
    // rests near the threshold between two adjacent pixel depths.
    if (next_active && stereo_active &&
        desired_shift >= stereo_shift - 0.65f &&
        desired_shift <= stereo_shift + 0.65f)
        next_shift = stereo_shift;
    if (next_active == stereo_active && next_shift == stereo_shift) return false;
    if (next_active != stereo_active) gfxSet3D(next_active);
    stereo_active = next_active;
    stereo_shift = next_shift;
    return true;
}

static const char *console_model_name(void) {
    switch (console_model) {
        case CFG_MODEL_3DS: return "Old 3DS";
        case CFG_MODEL_3DSXL: return "Old 3DS XL";
        case CFG_MODEL_2DS: return "Old 2DS";
        case CFG_MODEL_N3DS: return "New 3DS";
        case CFG_MODEL_N3DSXL: return "New 3DS XL";
        case CFG_MODEL_N2DSXL: return "New 2DS XL";
        default: return "non detectee (2D)";
    }
}

static SampleAxis make_axis_sample(unsigned coordinate, unsigned dimension,
                                   unsigned stride) {
    unsigned limit = (dimension - 1) << 8;
    if (coordinate > limit) coordinate = limit;
    unsigned first = coordinate >> 8;
    unsigned second = first + 1 < dimension ? first + 1 : first;
    SampleAxis sample = { first * stride, second * stride, coordinate & 255 };
    return sample;
}

static inline u8 blend_channel(const u8 *a, const u8 *b, const u8 *c, const u8 *d,
                               unsigned channel, int horizontal, int vertical) {
    // Algebraically identical to the previous bilinear filter, with three
    // multiplies per channel instead of six. No intermediate rounding.
    int top = (int)a[channel] * 256 + ((int)b[channel] - a[channel]) * horizontal;
    int bottom = (int)c[channel] * 256 + ((int)d[channel] - c[channel]) * horizontal;
    return (u8)((top * 256 + (bottom - top) * vertical + 32768) >> 16);
}

static bool render_current_image(void) {
    u8 *framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    u8 *right_framebuffer = stereo_active ?
        gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL) : NULL;
    if (!framebuffer || !current_image_pixels || !current_image_w || !current_image_h)
        return false;
    if (stereo_active && !right_framebuffer) return false;
    clear_top();
    unsigned rotated_w = (rotation_quadrants & 1) ? current_image_h : current_image_w;
    unsigned rotated_h = (rotation_quadrants & 1) ? current_image_w : current_image_h;
    unsigned base_w, base_h;
    if (!fit_display_dimensions(rotated_w, rotated_h, &base_w, &base_h)) return false;
    shown_width = base_w;
    shown_height = base_h;
    unsigned draw_w = base_w * zoom_percent / 100;
    unsigned draw_h = base_h * zoom_percent / 100;
    int max_pan_x = draw_w > TOP_WIDTH ? ((int)draw_w - TOP_WIDTH) / 2 : 0;
    int max_pan_y = draw_h > TOP_HEIGHT ? ((int)draw_h - TOP_HEIGHT) / 2 : 0;
    if (pan_offset_x < -max_pan_x) pan_offset_x = -max_pan_x;
    if (pan_offset_x > max_pan_x) pan_offset_x = max_pan_x;
    if (pan_offset_y < -max_pan_y) pan_offset_y = -max_pan_y;
    if (pan_offset_y > max_pan_y) pan_offset_y = max_pan_y;
    int x0 = ((int)TOP_WIDTH - (int)draw_w) / 2 + pan_offset_x;
    int y0 = ((int)TOP_HEIGHT - (int)draw_h) / 2 + pan_offset_y;
    int depth = stereo_active ? stereo_shift : 0;
    int x_start = x0 < -depth ? -depth : x0;
    int y_start = y0 < 0 ? 0 : y0;
    int x_end = x0 + (int)draw_w > TOP_WIDTH + depth ?
        TOP_WIDTH + depth : x0 + (int)draw_w;
    int y_end = y0 + (int)draw_h > TOP_HEIGHT ? TOP_HEIGHT : y0 + (int)draw_h;
    RenderColumn columns[TOP_WIDTH + 2 * MAX_STEREO_SHIFT];
    SampleAxis rows[TOP_HEIGHT];
    unsigned row_offsets[TOP_HEIGHT];
    unsigned column_count = (unsigned)(x_end - x_start);
    unsigned row_count = (unsigned)(y_end - y_start);
    if (column_count > TOP_WIDTH + 2 * MAX_STEREO_SHIFT || row_count > TOP_HEIGHT)
        return false;
    bool swapped_axes = (rotation_quadrants & 1) != 0;
    const u8 *sample_pixels = current_image_pixels;
    unsigned sample_w = current_image_w, sample_h = current_image_h;
    // Filtered smaller levels prevent aliasing in the overview. Zoom always
    // selects a level with enough detail; the original buffer stays intact.
    for (unsigned level = 0; level < 2 && image_levels[level].pixels; level++) {
        unsigned width = swapped_axes ? image_levels[level].height : image_levels[level].width;
        unsigned height = swapped_axes ? image_levels[level].width : image_levels[level].height;
        if (width < draw_w || height < draw_h) break;
        sample_pixels = image_levels[level].pixels;
        sample_w = image_levels[level].width;
        sample_h = image_levels[level].height;
    }
    unsigned sampled_rotated_w = swapped_axes ? sample_h : sample_w;
    unsigned sampled_rotated_h = swapped_axes ? sample_w : sample_h;
    unsigned row_stride = sample_w * 3;
    unsigned column_dimension = swapped_axes ? sample_h : sample_w;
    unsigned row_dimension = swapped_axes ? sample_w : sample_h;
    unsigned column_stride = swapped_axes ? row_stride : 3;
    unsigned sample_row_stride = swapped_axes ? 3 : row_stride;

    // Compute geometry once per column/row, not once per pixel. In particular,
    // no 64-bit divides, coordinate clamps or rotation switches remain in the
    // pixel loop on the Old 3DS ARM11.
    for (unsigned i = 0; i < column_count; i++) {
        int x = x_start + (int)i;
        unsigned view = (unsigned)((u64)(x - x0) * 100 * 256 / zoom_percent);
        unsigned coordinate = (unsigned)((u64)view * sampled_rotated_w / base_w);
        unsigned limit = (column_dimension - 1) << 8;
        if (coordinate > limit) coordinate = limit;
        if (rotation_quadrants == 1 || rotation_quadrants == 2)
            coordinate = limit - coordinate;
        columns[i].sample = make_axis_sample(coordinate, column_dimension, column_stride);
        int left_x = x - depth, right_x = x + depth;
        columns[i].left_visible = left_x >= 0 && left_x < TOP_WIDTH;
        columns[i].right_visible = right_framebuffer && right_x >= 0 && right_x < TOP_WIDTH;
        columns[i].left_column = columns[i].left_visible ? (size_t)left_x * TOP_HEIGHT * 3 : 0;
        columns[i].right_column = columns[i].right_visible ? (size_t)right_x * TOP_HEIGHT * 3 : 0;
    }
    for (unsigned i = 0; i < row_count; i++) {
        int y = y_start + (int)i;
        unsigned view = (unsigned)((u64)(y - y0) * 100 * 256 / zoom_percent);
        unsigned coordinate = (unsigned)((u64)view * sampled_rotated_h / base_h);
        unsigned limit = (row_dimension - 1) << 8;
        if (coordinate > limit) coordinate = limit;
        if (rotation_quadrants == 2 || rotation_quadrants == 3)
            coordinate = limit - coordinate;
        rows[i] = make_axis_sample(coordinate, row_dimension, sample_row_stride);
        row_offsets[i] = (TOP_HEIGHT - 1 - (unsigned)y) * 3;
    }

    // Small tiles retain both decoded pixels and portrait framebuffer columns
    // in the CPU cache. The same filtered pixel is reused for both 3D eyes.
    for (unsigned tile_y = 0; tile_y < row_count; tile_y += 8) {
        unsigned tile_end_y = tile_y + 8 < row_count ? tile_y + 8 : row_count;
        for (unsigned tile_x = 0; tile_x < column_count; tile_x += 8) {
            unsigned tile_end_x = tile_x + 8 < column_count ? tile_x + 8 : column_count;
            for (unsigned x = tile_x; x < tile_end_x; x++) {
                const RenderColumn *column = &columns[x];
                u8 *left = column->left_visible ? framebuffer + column->left_column : NULL;
                u8 *right = column->right_visible ? right_framebuffer + column->right_column : NULL;
                for (unsigned y = tile_y; y < tile_end_y; y++) {
                    const SampleAxis *row = &rows[y];
                    const u8 *a = sample_pixels + row->first + column->sample.first;
                    const u8 *b = sample_pixels + row->first + column->sample.second;
                    const u8 *c = sample_pixels + row->second + column->sample.first;
                    const u8 *d = sample_pixels + row->second + column->sample.second;
                    int fx = (int)column->sample.fraction, fy = (int)row->fraction;
                    u8 red = blend_channel(a, b, c, d, 0, fx, fy);
                    u8 green = blend_channel(a, b, c, d, 1, fx, fy);
                    u8 blue = blend_channel(a, b, c, d, 2, fx, fy);
                    unsigned offset = row_offsets[y];
                    if (left) { left[offset] = blue; left[offset + 1] = green; left[offset + 2] = red; }
                    if (right) { right[offset] = blue; right[offset + 1] = green; right[offset + 2] = red; }
                }
            }
        }
    }
    snprintf(status_text, sizeof(status_text), "%u x %u affiche en %u x %u",
             image_width, image_height, shown_width, shown_height);
    return true;
}

static int circle_axis(int value) {
    if (value > 156) value = 156;
    if (value < -156) value = -156;
    return value > 30 ? value - 30 : value < -30 ? value + 30 : 0;
}

static bool move_image_view(circlePosition circle, unsigned elapsed_ms) {
    if (zoom_percent <= 100 || !current_image_pixels) {
        pan_remainder_x = pan_remainder_y = 0;
        return false;
    }
    unsigned width = (rotation_quadrants & 1) ? current_image_h : current_image_w;
    unsigned height = (rotation_quadrants & 1) ? current_image_w : current_image_h;
    unsigned base_w, base_h;
    if (!fit_display_dimensions(width, height, &base_w, &base_h)) return false;
    int draw_w = (int)(base_w * zoom_percent / 100);
    int draw_h = (int)(base_h * zoom_percent / 100);
    int max_x = draw_w > TOP_WIDTH ? (draw_w - TOP_WIDTH) / 2 : 0;
    int max_y = draw_h > TOP_HEIGHT ? (draw_h - TOP_HEIGHT) / 2 : 0;
    int old_x = pan_offset_x, old_y = pan_offset_y;
    int horizontal = circle_axis(circle.dx), vertical = circle_axis(circle.dy);
    if (!horizontal) pan_remainder_x = 0;
    if (!vertical) pan_remainder_y = 0;
    // Screen pixels per second, proportional to stick pressure. Downward
    // stick motion (negative dy) reveals the lower part of the photo.
    pan_remainder_x -= horizontal * (int)elapsed_ms * 220 / 126;
    pan_remainder_y += vertical * (int)elapsed_ms * 220 / 126;
    int step_x = pan_remainder_x / 1000, step_y = pan_remainder_y / 1000;
    pan_remainder_x -= step_x * 1000;
    pan_remainder_y -= step_y * 1000;
    pan_offset_x += step_x;
    pan_offset_y += step_y;
    if (pan_offset_x < -max_x) { pan_offset_x = -max_x; pan_remainder_x = 0; }
    if (pan_offset_x > max_x) { pan_offset_x = max_x; pan_remainder_x = 0; }
    if (pan_offset_y < -max_y) { pan_offset_y = -max_y; pan_remainder_y = 0; }
    if (pan_offset_y > max_y) { pan_offset_y = max_y; pan_remainder_y = 0; }
    return old_x != pan_offset_x || old_y != pan_offset_y;
}

static void deselect_image(void) {
    free_image_levels();
    free(current_image_pixels);
    current_image_pixels = NULL;
    current_image_w = current_image_h = 0;
    image_width = image_height = shown_width = shown_height = 0;
    current_path[0] = '\0';
    viewing_image = false;
    zoom_percent = 100;
    rotation_quadrants = 0;
    pan_offset_x = pan_offset_y = 0;
    pan_remainder_x = pan_remainder_y = 0;
    snprintf(status_text, sizeof(status_text), "Choisis un dossier ou une image.");
    clear_top();
}

static void put_pixel(u8 *framebuffer, int x, int y, u8 r, u8 g, u8 b) {
    if (x < 0 || x >= TOP_WIDTH || y < 0 || y >= TOP_HEIGHT) return;
    size_t at = top_pixel_offset((unsigned)x, (unsigned)y);
    framebuffer[at] = b;
    framebuffer[at + 1] = g;
    framebuffer[at + 2] = r;
}

static void fill_rect(u8 *framebuffer, int x, int y, int width, int height,
                      u8 r, u8 g, u8 b) {
    for (int py = y; py < y + height; py++)
        for (int px = x; px < x + width; px++) put_pixel(framebuffer, px, py, r, g, b);
}

static const u8 *font_glyph(char ch) {
    static const u8 letters[26][5] = {
        {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},
        {0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x22,0x1C},
        {0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
        {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},
        {0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},
        {0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
        {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},
        {0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},
        {0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
        {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},
        {0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},
        {0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
        {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43}
    };
    static const u8 digits[10][5] = {
        {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},
        {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
        {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},
        {0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
        {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E}
    };
    static const u8 colon[5] = {0,0x36,0x36,0,0};
    static const u8 plus[5] = {0x08,0x08,0x3E,0x08,0x08};
    static const u8 minus[5] = {0x08,0x08,0x08,0x08,0x08};
    static const u8 slash[5] = {0x20,0x10,0x08,0x04,0x02};
    static const u8 apostrophe[5] = {0,0x07,0x03,0,0};
    static const u8 less[5] = {0x08,0x14,0x22,0x41,0};
    static const u8 greater[5] = {0,0x41,0x22,0x14,0x08};
    static const u8 space[5] = {0,0,0,0,0};
    static const u8 period[5] = {0,0x60,0x60,0,0};
    static const u8 left_paren[5] = {0,0x1C,0x22,0x41,0};
    static const u8 right_paren[5] = {0,0x41,0x22,0x1C,0};
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    if (ch >= 'A' && ch <= 'Z') return letters[(unsigned)(ch - 'A')];
    if (ch >= '0' && ch <= '9') return digits[(unsigned)(ch - '0')];
    if (ch == ':') return colon;
    if (ch == '+') return plus;
    if (ch == '-') return minus;
    if (ch == '/') return slash;
    if (ch == '\'') return apostrophe;
    if (ch == '<') return less;
    if (ch == '>') return greater;
    if (ch == '.') return period;
    if (ch == '(') return left_paren;
    if (ch == ')') return right_paren;
    return space;
}

static void draw_text(u8 *framebuffer, int x, int y, const char *text,
                      unsigned scale, u8 r, u8 g, u8 b) {
    for (; *text; text++, x += (int)(6 * scale)) {
        const u8 *glyph = font_glyph(*text);
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (!(glyph[col] & (1u << row))) continue;
                fill_rect(framebuffer, x + col * (int)scale, y + row * (int)scale,
                          (int)scale, (int)scale, r, g, b);
            }
        }
    }
}

static void draw_first_run_guide(void) {
    u8 *framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    if (!framebuffer) return;
    clear_top();
    fill_rect(framebuffer, 18, 38, 364, 164, 50, 220, 255);
    fill_rect(framebuffer, 21, 41, 358, 158, 7, 12, 26);
    draw_text(framebuffer, 122, 52, "SHIELD PHOTO", 2, 90, 235, 255);
    draw_text(framebuffer, 176, 70, "BY YANIS", 1, 255, 255, 255);
    draw_text(framebuffer, 100, 82, "R: ZOOM +", 2, 255, 255, 255);
    draw_text(framebuffer, 100, 102, "L: ZOOM -", 2, 255, 255, 255);
    draw_text(framebuffer, 150, 132, "X: ROTATE", 1, 255, 255, 255);
    draw_text(framebuffer, 116, 142, "DPAD L/R: PHOTO", 1, 255, 255, 255);
    draw_text(framebuffer, 91, 154, "DPAD U/D: BRIGHTNESS", 1, 255, 255, 255);
    draw_text(framebuffer, 94, 166, "STICK: PAN IF ZOOMED", 1, 255, 255, 255);
    draw_text(framebuffer, 92, 182, "A: J'AI COMPRIS", 1, 90, 235, 255);
}

static bool guide_was_seen(void) {
    FILE *file = fopen(GUIDE_FLAG_PATH, "rb");
    if (!file) return false;
    fclose(file);
    return true;
}

static void draw_loading_screen(void) {
    u8 *framebuffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
    if (!framebuffer) return;
    clear_top();
    draw_text(framebuffer, 68, 74, "CHARGEMENT EN COURS...", 2, 90, 235, 255);
    draw_text(framebuffer, 104, 112, "(FREEZE POSSIBLE", 2, 255, 255, 255);
    draw_text(framebuffer, 104, 136, "AU DELA DE 2MIN)", 2, 255, 255, 255);
    if (stereo_active) {
        u8 *right = gfxGetFramebuffer(GFX_TOP, GFX_RIGHT, NULL, NULL);
        if (right) memcpy(right, framebuffer, TOP_WIDTH * TOP_HEIGHT * 3);
    }
    present_frame();
}

static void restore_top_after_loading(void) {
    if (guide_active) draw_first_run_guide();
    else if (current_image_pixels) render_current_image();
    else clear_top();
    present_frame();
}

static void remember_guide_seen(void) {
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/ShieldPhoto", 0777);
    FILE *file = fopen(GUIDE_FLAG_PATH, "wb");
    if (file) {
        fputc(1, file);
        fclose(file);
    }
}

static void change_brightness(int delta) {
    if (!lcd_ready) return;
    int next = brightness_level + delta;
    if (next < 1) next = 1;
    if (next > 5) next = 5;
    if (next == brightness_level) return;
    if (R_SUCCEEDED(GSPLCD_SetBrightness(GSPLCD_SCREEN_BOTH, (u32)next))) {
        brightness_level = next;
        brightness_changed = true;
    }
}

static void save_brightness_for_home(void) {
    if (!brightness_changed || !backlight_config_valid || !cfgu_service_ready) return;
    if (brightness_level == brightness_on_launch) return;
    backlight_config[1] = (u8)brightness_level;
    if (R_SUCCEEDED(CFG_SetConfigInfoBlk4(sizeof(backlight_config), 0x00050001,
                                          backlight_config)))
        (void)CFG_UpdateConfigSavegame();
}

static bool decode_jpeg(FILE *file) {
    struct jpeg_decompress_struct *decoder = (struct jpeg_decompress_struct *)calloc(1, sizeof(*decoder));
    JpegError *error = (JpegError *)calloc(1, sizeof(*error));
    Resampler *scale = (Resampler *)calloc(1, sizeof(*scale));
    u8 *volatile temporary = NULL;
    volatile bool created = false;
    volatile bool success = false;
    if (!decoder || !error || !scale) goto cleanup;

    decoder->err = jpeg_std_error(&error->base);
    error->base.error_exit = jpeg_fail;
    if (setjmp(error->jump)) goto cleanup;

    jpeg_create_decompress(decoder);
    created = true;
    jpeg_stdio_src(decoder, file);
    if (jpeg_read_header(decoder, TRUE) != JPEG_HEADER_OK) goto cleanup;
    if (!fit_dimensions(decoder->image_width, decoder->image_height, &shown_width, &shown_height))
        goto cleanup;
    image_width = decoder->image_width;
    image_height = decoder->image_height;

    decoder->out_color_space = JCS_RGB;
    decoder->scale_denom = 1;
    while (decoder->scale_denom < 8 &&
           (decoder->image_width / decoder->scale_denom > IMAGE_BUFFER_MAX_WIDTH * 2 ||
            decoder->image_height / decoder->scale_denom > IMAGE_BUFFER_MAX_HEIGHT * 2))
        decoder->scale_denom *= 2;
    jpeg_calc_output_dimensions(decoder);
    if (!jpeg_start_decompress(decoder) || decoder->output_components != 3 ||
        !decoder->output_width || !decoder->output_height) goto cleanup;

    unsigned width = decoder->output_width, height = decoder->output_height;
    unsigned fit_width, fit_height;
    if (!fit_dimensions(width, height, &fit_width, &fit_height)) goto cleanup;
    shown_width = fit_width;
    shown_height = fit_height;
    if (!resampler_init(scale, width, height, fit_width, fit_height)) goto cleanup;
    temporary = (u8 *)malloc((size_t)fit_width * 3);
    JSAMPARRAY row = (*decoder->mem->alloc_sarray)((j_common_ptr)decoder, JPOOL_IMAGE,
                                                   width * 3, 1);
    if (!temporary || !row) goto cleanup;

    while (decoder->output_scanline < decoder->output_height) {
        unsigned src_y = decoder->output_scanline;
        if (jpeg_read_scanlines(decoder, row, 1) != 1) goto cleanup;
        resampler_push_row(scale, row[0], src_y, 3, (u8 *)temporary);
    }
    if (!jpeg_finish_decompress(decoder)) goto cleanup;
    success = resampler_show(scale);

cleanup:
    if (created) jpeg_destroy_decompress(decoder);
    if (scale) { resampler_destroy(scale); free(scale); }
    free((void *)temporary);
    free(error);
    free(decoder);
    return (bool)success;
}

static bool decode_png(FILE *file) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); return false; }

    u8 *volatile row = NULL;
    u8 *volatile temporary = NULL;
    Resampler *scale = (Resampler *)calloc(1, sizeof(*scale));
    if (setjmp(png_jmpbuf(png))) {
        free((void *)row);
        free((void *)temporary);
        if (scale) { resampler_destroy(scale); free(scale); }
        png_destroy_read_struct(&png, &info, NULL);
        return false;
    }
    if (!scale) png_error(png, "Out of memory");

    png_init_io(png, file);
    png_read_info(png, info);
    png_uint_32 width = png_get_image_width(png, info);
    png_uint_32 height = png_get_image_height(png, info);
    if (!fit_dimensions(width, height, &shown_width, &shown_height) ||
        png_get_interlace_type(png, info) != PNG_INTERLACE_NONE)
        png_error(png, "Unsupported PNG dimensions or interlace");
    image_width = width;
    image_height = height;

    int color = png_get_color_type(png, info);
    int depth = png_get_bit_depth(png, info);
    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (!(color & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS))
        png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    png_read_update_info(png, info);

    png_size_t rowbytes = png_get_rowbytes(png, info);
    if (png_get_channels(png, info) != 4 || rowbytes < width * 4)
        png_error(png, "Unsupported PNG layout");
    unsigned fit_width, fit_height;
    if (!fit_dimensions(width, height, &fit_width, &fit_height)) png_error(png, "Bad dimensions");
    shown_width = fit_width;
    shown_height = fit_height;
    row = (u8 *)malloc(rowbytes);
    temporary = (u8 *)malloc((size_t)fit_width * 3);
    if (!row || !temporary || !resampler_init(scale, width, height, fit_width, fit_height))
        png_error(png, "Out of memory");

    for (unsigned src_y = 0; src_y < height; src_y++) {
        png_read_row(png, (png_bytep)row, NULL);
        resampler_push_row(scale, (const u8 *)row, src_y, 4, (u8 *)temporary);
    }
    png_read_end(png, info);
    bool success = resampler_show(scale);
    free((void *)row);
    free((void *)temporary);
    resampler_destroy(scale);
    free(scale);
    png_destroy_read_struct(&png, &info, NULL);
    return success;
}

static bool open_image(const char *name) {
    char image_path[PATH_SIZE];
    join_path(image_path, sizeof(image_path), current_dir, name);
    if (!image_path[0]) {
        snprintf(status_text, sizeof(status_text), "Chemin trop long.");
        return false;
    }
    draw_loading_screen();
    FILE *file = fopen(image_path, "rb");
    if (!file) {
        restore_top_after_loading();
        snprintf(status_text, sizeof(status_text), "Fichier inaccessible.");
        return false;
    }
    const char *dot = strrchr(name, '.');
    bool png_file = dot && (!strcasecmp(dot, ".png"));
    unsigned previous_width = image_width, previous_height = image_height;
    bool success = png_file ? decode_png(file) : decode_jpeg(file);
    fclose(file);
    if (!success) {
        image_width = previous_width;
        image_height = previous_height;
        restore_top_after_loading();
        snprintf(status_text, sizeof(status_text), "Image invalide ou format non pris en charge.");
        return false;
    }
    strcpy(current_path, image_path);
    viewing_image = true;
    snprintf(status_text, sizeof(status_text), "%u x %u affiche en %u x %u",
             image_width, image_height, shown_width, shown_height);
    return true;
}

static void go_parent(void) {
    if (is_sd_root(current_dir)) return;
    save_browser_cache();
    size_t len = strlen(current_dir);
    while (len > 0 && current_dir[len - 1] == '/') current_dir[--len] = '\0';
    char *slash = strrchr(current_dir, '/');
    if (slash && slash >= current_dir + 5) slash[1] = '\0';
    else strcpy(current_dir, "sdmc:/");
    if (restore_browser_cache()) return;
    selection = 0;
    if (scan_directory()) save_browser_cache();
}

static bool update_battery_status(u64 now) {
    if (battery_last_update && now - battery_last_update < 20000) return false;
    battery_last_update = now;
    int old_percent = battery_percent, old_temperature = battery_temperature_c;
    u8 readings[2];
    // MCU 0x0A is temperature, 0x0B is whole battery percentage. One short
    // register read every 20 seconds, independent of SD browsing and rendering.
    if (battery_service_ready &&
        R_SUCCEEDED(MCUHWC_ReadRegister(0x0A, readings, sizeof(readings)))) {
        battery_temperature_c = readings[0] <= 100 ? readings[0] : -1;
        battery_percent = readings[1] <= 100 ? (readings[1] / 5) * 5 : -1;
    } else {
        battery_percent = battery_temperature_c = -1;
    }
    return old_percent != battery_percent || old_temperature != battery_temperature_c;
}

static void draw_battery_footer(void) {
    consoleSelect(&bottom_console);
    // No newline on the final row: that would scroll the file list.
    printf("\x1b[s\x1b[30;1H\x1b[2K");
    if (battery_percent >= 0) printf("Batterie: %3d%%", battery_percent);
    else printf("Batterie:  --%%");
    if (battery_temperature_c >= 0) printf(" | Temp: %2d C", battery_temperature_c);
    else printf(" | Temp: -- C");
    printf("\x1b[u");
    bottom_frame_dirty = true;
}

static void draw_ui(void) {
    bottom_frame_dirty = true;
    consoleSelect(&bottom_console);
    consoleClear();
    printf(CONSOLE_CYAN "SHIELD PHOTO BY YANIS v0.1.2" CONSOLE_RESET "\n");
    printf("========================================\n");
    printf("SD : %.34s\n", current_dir);
    printf("Luminosite : %d/5\n", brightness_level);
    printf("Console : %s\n", console_model_name());
    printf("Images JPG/JPEG/PNG : %u\n\n", image_count);
    if (viewing_image) {
        printf(CONSOLE_GREEN "IMAGE AFFICHEE" CONSOLE_RESET "\n");
        print_safe_name(strrchr(current_path, '/') ? strrchr(current_path, '/') + 1 : current_path, 38);
        printf("\n");
        printf("Source : %u x %u\n", image_width, image_height);
        printf("A l'ecran : %u x %u\n\n", shown_width, shown_height);
        printf("Rotation : %u degres\n", rotation_quadrants * 90);
        printf("Zoom : %u%%\n", zoom_percent);
        printf("Affichage : %s\n", stereo_active ? "3D (curseur)" : "2D");
        printf(CONSOLE_YELLOW "%s" CONSOLE_RESET "\n\n", status_text);
        printf("Haut/Bas : luminosite | X : tourner\n");
        printf("Gauche/Droite : photo | L/R : zoom -/+\n");
        printf("Circle Pad : deplacement avec zoom\n");
        printf("Circle Pad actif seulement avec zoom\n");
        printf("B : retour a l'explorateur\n");
    } else {
        printf(CONSOLE_YELLOW "%s" CONSOLE_RESET "\n\n", status_text);
        int start = selection > 5 ? (int)selection - 5 : 0;
        for (int i = start; i < (int)entry_count && i < start + 12; i++) {
            printf(i == (int)selection ? CONSOLE_YELLOW "> " CONSOLE_RESET : "  ");
            print_safe_name(entries[i].name, 36);
            printf("%s\n", entries[i].directory ? "/" : "");
        }
        printf("\nHaut/Bas ou Circle Pad : choisir\n");
        printf("A : ouvrir\n");
        printf("B : retour au dossier parent\n");
        printf("START : quitter\n");
    }
    draw_battery_footer();
}

static void open_relative_image(int direction) {
    if (!image_count || selection >= entry_count) return;
    unsigned idx = selection;
    for (unsigned checked = 0; checked < image_count; checked++) {
        do {
            if (direction > 0) idx = (idx + 1) % entry_count;
            else idx = idx == 0 ? entry_count - 1 : idx - 1;
        } while (entries[idx].directory);
        if (open_image(entries[idx].name)) {
            selection = idx;
            return;
        }
    }
}

int main(void) {
    aptSetHomeAllowed(false);
    gfxInitDefault();
    gfxSet3D(false);
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    gfxSetDoubleBuffering(GFX_TOP, true);
    consoleInit(GFX_BOTTOM, &bottom_console);
    draw_loading_screen();
    appWifiGuardInit(&wifi_guard);
    cfgu_service_ready = R_SUCCEEDED(cfguInit());
    if (cfgu_service_ready && R_SUCCEEDED(CFGU_GetSystemModel(&console_model))) {
        stereo_supported = console_model == CFG_MODEL_3DS ||
                           console_model == CFG_MODEL_3DSXL;
    }
    if (cfgu_service_ready &&
        R_SUCCEEDED(CFGU_GetConfigInfoBlk2(sizeof(backlight_config), 0x00050001,
                                           backlight_config)) &&
        backlight_config[1] >= 1 && backlight_config[1] <= 5) {
        brightness_level = backlight_config[1];
        brightness_on_launch = brightness_level;
        backlight_config_valid = true;
    }
    lcd_ready = R_SUCCEEDED(gspLcdInit());
    battery_service_ready = R_SUCCEEDED(mcuHwcInit());
    update_battery_status(osGetTime());
    fsInit();
    guide_active = !guide_was_seen();
    if (guide_active) draw_first_run_guide();
    else clear_top();
    char initial_status[sizeof(status_text)];
    memcpy(initial_status, status_text, sizeof(initial_status));
    snprintf(status_text, sizeof(status_text), "Recherche des images...");
    draw_ui();
    present_frame();
    if (scan_directory()) {
        memcpy(status_text, initial_status, sizeof(status_text));
        save_browser_cache();
    }
    draw_ui();

    u64 last_input_time = osGetTime();
    while (aptMainLoop()) {
        u64 now = osGetTime();
        u64 elapsed = now - last_input_time;
        last_input_time = now;
        unsigned elapsed_ms = elapsed > 50 ? 50 : (unsigned)elapsed;
        bool image_changed = false;
        hidScanInput();
        u32 down = hidKeysDown();
        circlePosition circle;
        hidCircleRead(&circle);
        if (down & KEY_START) break;
        if (guide_active) {
            if (down & KEY_A) {
                remember_guide_seen();
                guide_active = false;
                clear_top();
                draw_ui();
            }
        } else if (viewing_image) {
            if (down & KEY_DUP) change_brightness(1);
            if (down & KEY_DDOWN) change_brightness(-1);
            if (down & KEY_B) {
                deselect_image();
            } else {
                if (down & KEY_X) {
                    rotation_quadrants = (rotation_quadrants + 1) & 3;
                    pan_offset_x = pan_offset_y = 0;
                    pan_remainder_x = pan_remainder_y = 0;
                    image_changed = true;
                }
                if (down & KEY_R) {
                    if (zoom_percent < 400) { zoom_percent += 25; image_changed = true; }
                }
                if (down & KEY_L) {
                    if (zoom_percent > 100) { zoom_percent -= 25; image_changed = true; }
                }
                if (down & KEY_DRIGHT) open_relative_image(1);
                if (down & KEY_DLEFT) open_relative_image(-1);
                if (move_image_view(circle, elapsed_ms)) image_changed = true;
            }
        } else {
            if ((down & (KEY_DUP | KEY_CPAD_UP)) && selection > 0) selection--;
            if ((down & (KEY_DDOWN | KEY_CPAD_DOWN)) && selection + 1 < entry_count) selection++;
            if (down & KEY_B) go_parent();
            if ((down & KEY_A) && entry_count) {
                if (entries[selection].directory) {
                    char next_dir[PATH_SIZE];
                    join_path(next_dir, sizeof(next_dir), current_dir, entries[selection].name);
                    if (!next_dir[0]) continue;
                    save_browser_cache();
                    strcpy(current_dir, next_dir);
                    size_t len = strlen(current_dir);
                    if (len + 1 < sizeof(current_dir) && current_dir[len - 1] != '/') {
                        current_dir[len++] = '/'; current_dir[len] = '\0';
                    }
                    selection = 0;
                    if (!restore_browser_cache() && scan_directory()) save_browser_cache();
                } else {
                    open_image(entries[selection].name);
                }
            }
        }
        bool stereo_changed = update_stereo_state();
        if ((image_changed || stereo_changed) && current_image_pixels && !guide_active)
            render_current_image();
        u32 ui_keys = down;
        if (viewing_image)
            ui_keys &= ~(KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT);
        if (ui_keys || stereo_changed) draw_ui();
        if (update_battery_status(now)) draw_battery_footer();
        present_frame();
    }

    save_brightness_for_home();
    appWifiGuardExit(&wifi_guard);
    fsExit();
    clear_browser_cache();
    free_image_levels();
    free(current_image_pixels);
    if (battery_service_ready) mcuHwcExit();
    if (cfgu_service_ready) cfguExit();
    if (lcd_ready) gspLcdExit();
    gfxExit();
    return 0;
}
