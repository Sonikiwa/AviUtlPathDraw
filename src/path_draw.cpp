#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <vector>
#include <cmath>
#include <map>
#include <fstream>
#include <commdlg.h>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
struct lua_State;
using LuaFunction = int (__cdecl*)(lua_State*);
struct LuaApi {
    ptrdiff_t (__cdecl* tointeger)(lua_State*, int);
    void* (__cdecl* touserdata)(lua_State*, int);
    int (__cdecl* type)(lua_State*, int);
    size_t (__cdecl* objlen)(lua_State*, int);
    void (__cdecl* pushboolean)(lua_State*, int);
    void (__cdecl* pushcclosure)(lua_State*, LuaFunction, int);
};
static LuaApi g_lua{};
static std::once_flag g_lua_initialized;
#include "filter.h"
#include <blend2d/blend2d.h>

enum PathType {
    PATH_CURVE,
    PATH_LINE
};

struct PathPoint {
    double x;
    double y;
};

struct PathData {
    PathType type;
    std::vector<PathPoint> pts;
    double size;
    uint8_t r, g, b;
    bool is_round;
    bool is_fill;
};

static std::map<int, std::vector<PathData>> g_db;
static std::mutex g_db_mutex;
static std::map<int, int> g_sel_map;
static int g_dragging_idx = -1;
static HWND g_hwndDlg = NULL;
static bool g_syncing_ui = false;
static std::atomic<int> g_img_w{1920};
static std::atomic<int> g_img_h{1080};

static double CanvasAspect() {
    return static_cast<double>(g_img_w.load()) / g_img_h.load();
}

// ExEdit UI Polling variables
static int g_last_show_check = -1;
static FILTER* g_last_fp = NULL;
static int g_last_data_id = 0;
static constexpr UINT kRefreshLayer = WM_APP + 734;

static void RefreshLayerPreview(FILTER* fp) {
    if (fp && fp->hwnd && fp->check[4]) PostMessageW(fp->hwnd, kRefreshLayer, 0, 0);
}

static inline uint8_t clamp8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static uint32_t ycp_to_prgb32(const PIXEL_YC& p) {
    int Y  = p.y  * 255 / 4096;
    int Cb = p.cb * 255 / 4096;
    int Cr = p.cr * 255 / 4096;
    int R = Y + (1402 * Cr) / 1000;
    int G = Y - (344 * Cb) / 1000 - ( 714 * Cr) / 1000;
    int B = Y + (1772 * Cb) / 1000;
    return 0xFF000000u | ((uint32_t)clamp8(R) << 16) | ((uint32_t)clamp8(G) << 8) | (uint32_t)clamp8(B);
}

static PIXEL_YC prgb32_to_ycp(uint32_t pixel) {
    const uint8_t B = (uint8_t)(pixel & 0xFF);
    const uint8_t G = (uint8_t)((pixel >> 8) & 0xFF);
    const uint8_t R = (uint8_t)((pixel >> 16) & 0xFF);
    const int luma = 299 * R + 587 * G + 114 * B;
    const int chroma_b = -169 * R - 331 * G + 500 * B;
    const int chroma_r = 500 * R - 419 * G - 81 * B;
    PIXEL_YC result;
    result.y = (short)(luma * 4096 / 255000);
    result.cb = (short)(chroma_b * 4096 / 255000);
    result.cr = (short)(chroma_r * 4096 / 255000);
    return result;
}

static void catmull_to_bezier(PathPoint p0, PathPoint p1, PathPoint p2, PathPoint p3, PathPoint& c1, PathPoint& c2) {
    c1.x = p1.x + (p2.x - p0.x) / 6.0;
    c1.y = p1.y + (p2.y - p0.y) / 6.0;
    c2.x = p2.x - (p3.x - p1.x) / 6.0;
    c2.y = p2.y - (p3.y - p1.y) / 6.0;
}

using PathDatabase = std::map<int, std::vector<PathData>>;
static constexpr int kMaxDataId = 999999;
static constexpr uint32_t kPathFileVersion = 0x31504450; // PDP1
static constexpr std::streamoff kMaxFileSize = 64 * 1024 * 1024;
static std::filesystem::path g_database_path;
static HANDLE g_database_lock = INVALID_HANDLE_VALUE;
static bool g_database_valid = false;

template<class T>
static bool ReadValue(std::istream& input, T& value) {
    return !!input.read(reinterpret_cast<char*>(&value), sizeof(value));
}

template<class T>
static void WriteValue(std::ostream& output, const T& value) {
    output.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

static bool ReadCount(std::istream& input, int& count, int element_size) {
    if (!ReadValue(input, count) || count < 0) return false;
    const auto start = input.tellg();
    input.seekg(0, std::ios::end);
    const auto remaining = input.tellg() - start;
    input.seekg(start);
    return input && count <= remaining / element_size;
}

static bool ReadPaths(std::istream& input, std::vector<PathData>& paths) {
    int count;
    if (!ReadCount(input, count, 21)) return false;
    for (int i = 0; i < count; ++i) {
        PathData path{};
        int type, points;
        uint8_t round, fill;
        if (!ReadValue(input, type) || (type != PATH_CURVE && type != PATH_LINE) ||
            !ReadValue(input, path.size) || !std::isfinite(path.size) ||
            path.size < 0 || path.size > 500 ||
            !ReadValue(input, path.r) || !ReadValue(input, path.g) ||
            !ReadValue(input, path.b) || !ReadValue(input, round) || round > 1 ||
            !ReadValue(input, fill) || fill > 1 || !ReadCount(input, points, 16)) {
            return false;
        }
        path.type = static_cast<PathType>(type);
        path.is_round = round != 0;
        path.is_fill = fill != 0;
        for (int j = 0; j < points; ++j) {
            PathPoint point;
            if (!ReadValue(input, point.x) || !ReadValue(input, point.y) ||
                !std::isfinite(point.x) || !std::isfinite(point.y) ||
                std::abs(point.x) > 10000 || std::abs(point.y) > 10000) return false;
            path.pts.push_back(point);
        }
        paths.push_back(std::move(path));
    }
    return true;
}

static void WritePaths(std::ostream& output, const std::vector<PathData>& paths) {
    WriteValue(output, static_cast<int>(paths.size()));
    for (const auto& path : paths) {
        WriteValue(output, static_cast<int>(path.type));
        WriteValue(output, path.size);
        WriteValue(output, path.r);
        WriteValue(output, path.g);
        WriteValue(output, path.b);
        WriteValue(output, static_cast<uint8_t>(path.is_round));
        WriteValue(output, static_cast<uint8_t>(path.is_fill));
        WriteValue(output, static_cast<int>(path.pts.size()));
        for (const auto& point : path.pts) {
            WriteValue(output, point.x);
            WriteValue(output, point.y);
        }
    }
}

static bool OpenInput(std::ifstream& input, const std::filesystem::path& path) {
    input.open(path, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() > kMaxFileSize) return false;
    return !!input.seekg(0);
}

static bool AtEnd(std::istream& input) {
    return input.peek() == EOF && input.eof() && !input.bad();
}

static bool WriteAtomically(const std::filesystem::path& path, const std::string& bytes) {
    if (bytes.size() > kMaxFileSize) return false;
    wchar_t temp[MAX_PATH];
    if (!GetTempFileNameW(path.parent_path().c_str(), L"pdr", 0, temp)) return false;
    const HANDLE file = CreateFileW(temp, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const DWORD length = static_cast<DWORD>(bytes.size());
        ok = WriteFile(file, bytes.data(), length, &written, nullptr) &&
             written == length && FlushFileBuffers(file);
        CloseHandle(file);
    }
    if (ok && MoveFileExW(temp, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    DeleteFileW(temp);
    return false;
}

// Caller holds g_db_mutex.
static bool SaveDatabase() {
    if (!g_database_valid || g_database_lock == INVALID_HANDLE_VALUE) return false;
    std::ostringstream output(std::ios::binary);
    WriteValue(output, static_cast<int>(g_db.size()));
    for (const auto& [id, paths] : g_db) {
        WriteValue(output, id);
        WritePaths(output, paths);
    }
    return output && WriteAtomically(g_database_path, output.str());
}

static bool LoadDatabase(const std::filesystem::path& path) {
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    std::ifstream input;
    int count;
    if (!OpenInput(input, path) || !ReadCount(input, count, 8)) return false;
    PathDatabase database;
    for (int i = 0; i < count; ++i) {
        int id;
        if (!ReadValue(input, id)) return false;
        auto [entry, inserted] = database.try_emplace(id);
        if (!inserted || !ReadPaths(input, entry->second)) return false;
    }
    if (!AtEnd(input)) return false;
    g_db.swap(database);
    return true;
}

static int GenerateNewID(int excluded = 0) {
    // Keep allocating above existing IDs so older projects retain their references.
    const auto end = g_db.upper_bound(kMaxDataId);
    const int last = end == g_db.begin() ? 0 : (std::max)(0, std::prev(end)->first);
    const int id = last + 1 == excluded ? last + 2 : last + 1;
    if (id <= kMaxDataId) return id;
    for (int candidate = 1; candidate <= kMaxDataId; ++candidate) {
        if (candidate != excluded && !g_db.count(candidate)) return candidate;
    }
    return 0;
}

static void RenderPaths(BLContext& ctx, const std::vector<PathData>& paths, int img_w, int img_h) {
    for (const auto& pd : paths) {
        if (pd.pts.empty()) continue;

        uint32_t line_color = 0xFF000000u | (pd.r << 16) | (pd.g << 8) | pd.b;
        
        if (pd.is_round) {
            ctx.set_stroke_caps(BL_STROKE_CAP_ROUND);
            ctx.set_stroke_join(BL_STROKE_JOIN_ROUND);
        } else {
            ctx.set_stroke_caps(BL_STROKE_CAP_BUTT);
            ctx.set_stroke_join(BL_STROKE_JOIN_MITER_CLIP);
        }
        
        ctx.set_stroke_style(BLRgba32(line_color));
        ctx.set_stroke_width(pd.size);

        if (pd.pts.size() == 1) {
            ctx.set_fill_style(BLRgba32(line_color));
            double px = (pd.pts[0].x * img_w) + (img_w / 2.0);
            double py = (pd.pts[0].y * img_w) + (img_h / 2.0);
            ctx.fill_circle(px, py, pd.size / 2.0);
            continue;
        }

        BLPath path;
        double start_x = (pd.pts[0].x * img_w) + (img_w / 2.0);
        double start_y = (pd.pts[0].y * img_w) + (img_h / 2.0);
        path.move_to(start_x, start_y);

        if (pd.type == PATH_LINE) {
            for (size_t i = 1; i < pd.pts.size(); ++i) {
                double px = (pd.pts[i].x * img_w) + (img_w / 2.0);
                double py = (pd.pts[i].y * img_w) + (img_h / 2.0);
                path.line_to(px, py);
            }
        } else {
            std::vector<PathPoint> p;
            p.reserve(pd.pts.size() + 2);
            p.push_back(pd.pts.front());
            p.insert(p.end(), pd.pts.begin(), pd.pts.end());
            p.push_back(pd.pts.back());

            double mv_x = (p[1].x * img_w) + (img_w / 2.0);
            double mv_y = (p[1].y * img_w) + (img_h / 2.0);
            path.move_to(mv_x, mv_y);

            for (size_t i = 1; i + 2 < p.size(); ++i) {
                PathPoint c1, c2;
                catmull_to_bezier(p[i-1], p[i], p[i+1], p[i+2], c1, c2);
                
                double cp1_x = (c1.x * img_w) + (img_w / 2.0);
                double cp1_y = (c1.y * img_w) + (img_h / 2.0);
                double cp2_x = (c2.x * img_w) + (img_w / 2.0);
                double cp2_y = (c2.y * img_w) + (img_h / 2.0);
                double end_x = (p[i+1].x * img_w) + (img_w / 2.0);
                double end_y = (p[i+1].y * img_w) + (img_h / 2.0);
                
                path.cubic_to(cp1_x, cp1_y, cp2_x, cp2_y, end_x, end_y);
            }
        }
        
        if (pd.is_fill && pd.pts.size() > 2) {
            ctx.set_fill_style(BLRgba32(line_color));
            ctx.fill_path(path);
        }
        ctx.stroke_path(path);
    }
}

static std::vector<PathData> CopyPaths(int id) {
    const std::lock_guard<std::mutex> lock(g_db_mutex);
    const auto entry = g_db.find(id);
    return entry == g_db.end() ? std::vector<PathData>{} : entry->second;
}

// ExEdit passes its own tightly packed BGRA image through light userdata.
static int RenderLayer(lua_State* lua) {
    const int id = static_cast<int>(g_lua.tointeger(lua, 1));
    auto* pixels = static_cast<uint32_t*>(g_lua.touserdata(lua, 2));
    const int width = static_cast<int>(g_lua.tointeger(lua, 3));
    const int height = static_cast<int>(g_lua.tointeger(lua, 4));
    if (id <= 0 || !pixels || width <= 0 || height <= 0 ||
        width > (8192 * 8192) / height || g_lua.type(lua, 2) != 7 /* LUA_TUSERDATA */ ||
        g_lua.objlen(lua, 2) < size_t(width) * height * sizeof(uint32_t)) {
        g_lua.pushboolean(lua, false);
        return 1;
    }
    bool rendered = false;
    try {
        const auto paths = CopyPaths(id);
        if (!paths.empty()) {
            BLImage image;
            BLContext ctx;
            if (!image.create_from_data(width, height, BL_FORMAT_PRGB32, pixels, intptr_t(width) * 4) &&
                !ctx.begin(image)) {
                ctx.clear_all();
                RenderPaths(ctx, paths, width, height);
                ctx.end();

                // Blend2D produces premultiplied alpha. ExEdit takes straight BGRA.
                const size_t length = size_t(width) * height;
                for (size_t i = 0; i < length; ++i) {
                    const uint32_t value = pixels[i];
                    const uint32_t alpha = value >> 24;
                    if (!alpha || alpha == 255) continue;
                    uint32_t straight = alpha << 24;
                    for (int shift = 0; shift <= 16; shift += 8) {
                        const uint32_t channel = (value >> shift) & 255;
                        straight |= (std::min)(255u, (channel * 255 + alpha / 2) / alpha) << shift;
                    }
                    pixels[i] = straight;
                }
                rendered = true;
            }
        }
    } catch (const std::exception&) {
        rendered = false;
    }
    g_lua.pushboolean(lua, rendered);
    return 1;
}

extern "C" int luaopen_path_draw_canvas(lua_State* lua) {
    const HMODULE lua_dll = GetModuleHandleW(L"lua51.dll");
    if (!lua_dll) return 0;
    std::call_once(g_lua_initialized, [lua_dll] {
        g_lua = {
        reinterpret_cast<decltype(g_lua.tointeger)>(GetProcAddress(lua_dll, "lua_tointeger")),
        reinterpret_cast<decltype(g_lua.touserdata)>(GetProcAddress(lua_dll, "lua_touserdata")),
        reinterpret_cast<decltype(g_lua.type)>(GetProcAddress(lua_dll, "lua_type")),
        reinterpret_cast<decltype(g_lua.objlen)>(GetProcAddress(lua_dll, "lua_objlen")),
        reinterpret_cast<decltype(g_lua.pushboolean)>(GetProcAddress(lua_dll, "lua_pushboolean")),
        reinterpret_cast<decltype(g_lua.pushcclosure)>(GetProcAddress(lua_dll, "lua_pushcclosure"))
        };
    });
    const auto& api = g_lua;
    if (!api.tointeger || !api.touserdata || !api.type || !api.objlen ||
        !api.pushboolean || !api.pushcclosure) return 0;
    g_lua.pushcclosure(lua, RenderLayer, 0);
    return 1;
}

BOOL func_proc(FILTER *fp, FILTER_PROC_INFO *fpip) {
    const int img_w = fpip->w;
    const int img_h = fpip->h;
    const int buf_w = fpip->max_w;
    PIXEL_YC * const ycp = fpip->ycp_edit;

    if (img_w <= 0 || img_h <= 0) return TRUE;
    g_img_w = img_w;
    g_img_h = img_h;
    if (fp->check[4]) return TRUE;

    if (fp->track[4] == 0) {
        std::unique_lock<std::mutex> lock(g_db_mutex);
        int new_id = GenerateNewID();
        if (!new_id) return TRUE;
        fp->track[4] = new_id;

        PathData pd;
        pd.type = PATH_CURVE;
        pd.size = fp->track[0];
        pd.r = fp->track[1]; pd.g = fp->track[2]; pd.b = fp->track[3];
        pd.is_round = (fp->check[0] != 0);
        pd.is_fill = (fp->check[1] != 0);
        pd.pts.push_back({-0.1, 0.0});
        pd.pts.push_back({0.1, 0.0});
        g_db[new_id].push_back(pd);
        g_sel_map[new_id] = 0;

        SaveDatabase();
        lock.unlock();
        if (fp->exfunc) fp->exfunc->filter_window_update(fp);
    }

    const auto current_paths = CopyPaths(fp->track[4]);
    if (current_paths.empty()) return TRUE;

    std::vector<uint32_t> pix_buf((size_t)img_w * img_h);
    for (int row = 0; row < img_h; ++row) {
        const PIXEL_YC* src_row = &ycp[row * buf_w];
        uint32_t* dst_row = &pix_buf[row * img_w];
        for (int col = 0; col < img_w; ++col) {
            dst_row[col] = ycp_to_prgb32(src_row[col]);
        }
    }

    BLImage img;
    img.create_from_data(img_w, img_h, BL_FORMAT_PRGB32, pix_buf.data(), (intptr_t)(img_w * 4));
    BLContext ctx(img);

    RenderPaths(ctx, current_paths, img_w, img_h);
    ctx.end();

    for (int row = 0; row < img_h; ++row) {
        const uint32_t* src_row = &pix_buf[row * img_w];
        PIXEL_YC* dst_row = &ycp[row * buf_w];
        for (int col = 0; col < img_w; ++col) {
            dst_row[col] = prgb32_to_ycp(src_row[col]);
        }
    }
    return TRUE;
}

void draw_canvas(HWND hwnd, FILTER* fp) {
    const std::lock_guard<std::mutex> lock(g_db_mutex);
    int current_id = fp ? fp->track[4] : 0;
    const auto entry = g_db.find(current_id);
    const std::vector<PathData> empty;
    const auto& current_paths = entry == g_db.end() ? empty : entry->second;
    const auto selection = g_sel_map.find(current_id);
    const int selected_path = selection == g_sel_map.end() ? 0 : selection->second;

    RECT rect;
    GetClientRect(hwnd, &rect);
    int w = rect.right - rect.left;
    int h = rect.bottom - rect.top;

    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    HDC hdcMem = CreateCompatibleDC(hdc);
    HBITMAP hbmMem = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP hbmOld = (HBITMAP)SelectObject(hdcMem, hbmMem);

    HBRUSH hbrBg = CreateSolidBrush(RGB(40, 40, 40));
    FillRect(hdcMem, &rect, hbrBg);
    DeleteObject(hbrBg);

    int btn_h = 50;
    int canvas_area_h = h - btn_h;
    if (canvas_area_h < 10) canvas_area_h = 10;
    
    double aspect = CanvasAspect();
    double cw = w;
    double ch = cw / aspect;
    if (ch > canvas_area_h) {
        ch = canvas_area_h;
        cw = ch * aspect;
    }
    double ox = (w - cw) / 2.0;
    double oy = btn_h + (canvas_area_h - ch) / 2.0;

    RECT rcCanvas = { (LONG)ox, (LONG)oy, (LONG)(ox + cw), (LONG)(oy + ch) };
    HBRUSH hbrCanvas = CreateSolidBrush(RGB(240, 240, 240));
    FillRect(hdcMem, &rcCanvas, hbrCanvas);
    DeleteObject(hbrCanvas);

    HBRUSH hbrBtn = CreateSolidBrush(RGB(70, 70, 70));
    RECT rcCurve = {10, 10, 80, 40};
    RECT rcLine  = {90, 10, 160, 40};
    RECT rcDel   = {170, 10, 240, 40};
    FillRect(hdcMem, &rcCurve, hbrBtn);
    FillRect(hdcMem, &rcLine, hbrBtn);
    FillRect(hdcMem, &rcDel, hbrBtn);
    DeleteObject(hbrBtn);

    SetBkMode(hdcMem, TRANSPARENT);
    SetTextColor(hdcMem, RGB(255, 255, 255));
    DrawTextA(hdcMem, "+ Curve", -1, &rcCurve, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DrawTextA(hdcMem, "+ Line", -1, &rcLine, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DrawTextA(hdcMem, "Delete", -1, &rcDel, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    double scale = 1.0;
    if (g_img_w > 0) scale = cw / (double)g_img_w;

    for (size_t pidx = 0; pidx < current_paths.size(); ++pidx) {
        auto& pd = current_paths[pidx];
        bool is_sel = ((int)pidx == selected_path);

        int pen_size = (int)(pd.size * scale);
        if (pen_size < 1) pen_size = 1;

        COLORREF color = RGB(pd.b, pd.g, pd.r);
        if (!is_sel) {
            color = RGB(pd.b / 2, pd.g / 2, pd.r / 2);
        }

        HPEN hPenLine = CreatePen(PS_SOLID, pen_size, color);
        SelectObject(hdcMem, hPenLine);

        if (pd.pts.size() > 1) {
            if (pd.type == PATH_LINE) {
                MoveToEx(hdcMem, (int)(ox + cw / 2.0 + pd.pts[0].x * cw), (int)(oy + ch / 2.0 + pd.pts[0].y * cw), NULL);
                for (size_t i = 1; i < pd.pts.size(); ++i) {
                    LineTo(hdcMem, (int)(ox + cw / 2.0 + pd.pts[i].x * cw), (int)(oy + ch / 2.0 + pd.pts[i].y * cw));
                }
            } else {
                std::vector<PathPoint> p;
                p.reserve(pd.pts.size() + 2);
                p.push_back(pd.pts.front());
                p.insert(p.end(), pd.pts.begin(), pd.pts.end());
                p.push_back(pd.pts.back());

                MoveToEx(hdcMem, (int)(ox + cw / 2.0 + p[1].x * cw), (int)(oy + ch / 2.0 + p[1].y * cw), NULL);
                for (size_t i = 1; i + 2 < p.size(); ++i) {
                    PathPoint c1, c2;
                    catmull_to_bezier(p[i-1], p[i], p[i+1], p[i+2], c1, c2);
                    POINT pts[3] = {
                        { (int)(ox + cw / 2.0 + c1.x * cw), (int)(oy + ch / 2.0 + c1.y * cw) },
                        { (int)(ox + cw / 2.0 + c2.x * cw), (int)(oy + ch / 2.0 + c2.y * cw) },
                        { (int)(ox + cw / 2.0 + p[i+1].x * cw), (int)(oy + ch / 2.0 + p[i+1].y * cw) }
                    };
                    PolyBezierTo(hdcMem, pts, 3);
                }
            }
        }
        DeleteObject(hPenLine);

        HBRUSH hbrDot = CreateSolidBrush(is_sel ? RGB(255, 50, 50) : RGB(150, 150, 150));
        HPEN hPenDot = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
        SelectObject(hdcMem, hbrDot);
        SelectObject(hdcMem, hPenDot);

        int rad = is_sel ? 5 : 3;
        for (size_t i = 0; i < pd.pts.size(); ++i) {
            int px = (int)(ox + cw / 2.0 + pd.pts[i].x * cw);
            int py = (int)(oy + ch / 2.0 + pd.pts[i].y * cw);
            Ellipse(hdcMem, px - rad, py - rad, px + rad, py + rad);
        }

        DeleteObject(hbrDot);
        DeleteObject(hPenDot);
    }

    BitBlt(hdc, 0, 0, w, h, hdcMem, 0, 0, SRCCOPY);

    SelectObject(hdcMem, hbmOld);
    DeleteObject(hbmMem);
    DeleteDC(hdcMem);
    EndPaint(hwnd, &ps);
}

static void SyncPathStyle(FILTER* fp, const PathData& path) {
    fp->track[0] = static_cast<int>(path.size);
    fp->track[1] = path.r;
    fp->track[2] = path.g;
    fp->track[3] = path.b;
    fp->check[0] = path.is_round;
    fp->check[1] = path.is_fill;
}

static bool ReadPathFile(const std::filesystem::path& path, std::vector<PathData>& paths) {
    std::ifstream input;
    uint32_t version;
    return OpenInput(input, path) && ReadValue(input, version) &&
           version == kPathFileVersion && ReadPaths(input, paths) && AtEnd(input);
}

static void PathFileCommand(HWND hwnd, FILTER* fp, bool save) {
    if (!fp) return;
    const int current_id = fp->track[4];
    std::ostringstream output(std::ios::binary);
    if (save) {
        std::unique_lock<std::mutex> lock(g_db_mutex);
        const auto current = g_db.find(current_id);
        if (current == g_db.end()) {
            lock.unlock();
            MessageBoxW(hwnd, L"保存するパスがありません。", L"Path Draw", MB_OK | MB_ICONINFORMATION);
            return;
        }
        WriteValue(output, kPathFileVersion);
        WritePaths(output, current->second);
    }

    wchar_t filename[MAX_PATH] = {};
    OPENFILENAMEW dialog = {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = hwnd;
    dialog.lpstrFilter = L"Path Draw (*.pdpath)\0*.pdpath\0";
    dialog.lpstrFile = filename;
    dialog.nMaxFile = ARRAYSIZE(filename);
    dialog.lpstrDefExt = L"pdpath";
    dialog.lpstrTitle = save ? L"パスに名前を付けて保存" : L"パスを開く";
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
                   (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (!(save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))) {
        if (CommDlgExtendedError()) {
            MessageBoxW(hwnd, L"ファイル選択画面を開けませんでした。", L"Path Draw", MB_OK | MB_ICONERROR);
        }
        return;
    }

    const std::filesystem::path path(filename);
    if (save) {
        if (_wcsicmp(path.extension().c_str(), L".pdpath") != 0 ||
            !output || !WriteAtomically(path, output.str())) {
            MessageBoxW(hwnd, L".pdpath ファイルに保存できませんでした。", L"Path Draw", MB_OK | MB_ICONERROR);
        }
        return;
    }

    if (reinterpret_cast<FILTER*>(GetWindowLongPtr(hwnd, DWLP_USER)) != fp ||
        fp->track[4] != current_id) {
        MessageBoxW(hwnd, L"編集対象が切り替わったため、読み込みを中止しました。",
                    L"Path Draw", MB_OK | MB_ICONINFORMATION);
        return;
    }

    std::vector<PathData> paths;
    if (!ReadPathFile(path, paths)) {
        MessageBoxW(hwnd, L"パスを読み込めませんでした。", L"Path Draw", MB_OK | MB_ICONERROR);
        return;
    }

    std::unique_lock<std::mutex> lock(g_db_mutex);
    const int id = GenerateNewID(current_id);
    if (!id) {
        lock.unlock();
        MessageBoxW(hwnd, L"空いているデータ ID がありません。", L"Path Draw", MB_OK | MB_ICONERROR);
        return;
    }
    auto& imported = g_db.emplace(id, std::move(paths)).first->second;
    g_sel_map[id] = 0;
    g_dragging_idx = -1;
    g_syncing_ui = true;
    fp->track[4] = id;
    g_last_data_id = id;
    if (!imported.empty()) SyncPathStyle(fp, imported.front());
    const bool persisted = SaveDatabase();
    lock.unlock();
    InvalidateRect(hwnd, nullptr, FALSE);
    if (fp->exfunc && fp->exfunc->filter_window_update) fp->exfunc->filter_window_update(fp);
    if (fp->hwnd) SendMessage(fp->hwnd, WM_COMMAND, MAKEWPARAM(0, EN_CHANGE), 0);
    g_syncing_ui = false;
    RefreshLayerPreview(fp);
    if (!persisted) {
        MessageBoxW(hwnd, L"パスを開きましたが、AviUtl の自動保存ファイルを更新できませんでした。編集内容は .pdpath に保存してください。",
                    L"Path Draw", MB_OK | MB_ICONWARNING);
    }
}

static void CopyLayerId(HWND window, FILTER* fp) {
    const int id = fp ? fp->track[4] : 0;
    if (id <= 0 || CopyPaths(id).empty()) {
        MessageBoxW(window, L"先にキャンバスにパスを描いてください。", L"Path Draw", MB_OK | MB_ICONINFORMATION);
        return;
    }

    wchar_t text[16];
    const int length = swprintf_s(text, L"%d", id);
    if (length < 1 || !OpenClipboard(window)) return;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, (length + 1) * sizeof(wchar_t));
    if (data) {
        void* target = GlobalLock(data);
        if (target) {
            std::memcpy(target, text, (length + 1) * sizeof(wchar_t));
            GlobalUnlock(data);
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data)) data = nullptr;
        }
        if (data) GlobalFree(data);
    }
    CloseClipboard();
}

INT_PTR CALLBACK DialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    FILTER* fp = (FILTER*)GetWindowLongPtr(hwndDlg, DWLP_USER);

    switch (uMsg) {
        case WM_INITDIALOG:
            SetWindowLongPtr(hwndDlg, DWLP_USER, (LONG_PTR)lParam);
            return TRUE;

        case WM_COMMAND:
            if (LOWORD(wParam) == 103) {
                CopyLayerId(hwndDlg, fp);
                return TRUE;
            }
            if (LOWORD(wParam) == 101 || LOWORD(wParam) == 102) {
                // Keep AviUtl from unloading the plugin while a file dialog is open.
                const HWND owner = fp ? GetAncestor(fp->hwnd, GA_ROOTOWNER) : nullptr;
                const bool disable_owner = owner && owner != hwndDlg && IsWindowEnabled(owner);
                if (disable_owner) EnableWindow(owner, FALSE);
                PathFileCommand(hwndDlg, fp, LOWORD(wParam) == 102);
                if (disable_owner) EnableWindow(owner, TRUE);
                return TRUE;
            }
            break;

        case WM_PAINT:
            draw_canvas(hwndDlg, fp);
            return 0;

        case WM_LBUTTONDOWN:
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: {
            if (!fp) return FALSE;
            if (uMsg == WM_LBUTTONUP) ReleaseCapture();
            std::unique_lock<std::mutex> lock(g_db_mutex);
            int current_id = fp->track[4];
            if (!g_db.count(current_id) || current_id == 0) {
                if (uMsg != WM_LBUTTONDOWN) return FALSE;
                current_id = GenerateNewID(current_id);
                if (!current_id) return FALSE;
                fp->track[4] = current_id;
                g_last_data_id = current_id;
                g_dragging_idx = -1;
            }
            auto& current_paths = g_db[current_id];
            int& selected_path = g_sel_map[current_id];

            POINT pt;
            pt.x = (short)LOWORD(lParam);
            pt.y = (short)HIWORD(lParam);

            bool needs_update = false;
            bool needs_save = false;

            if (uMsg == WM_LBUTTONDOWN && pt.y >= 10 && pt.y <= 40) {
                if ((pt.x >= 10 && pt.x <= 80) || (pt.x >= 90 && pt.x <= 160)) {
                    PathData pd;
                    pd.type = (pt.x <= 80) ? PATH_CURVE : PATH_LINE;
                    pd.size = fp->track[0];
                    pd.r = fp->track[1]; pd.g = fp->track[2]; pd.b = fp->track[3];
                    pd.is_round = (fp->check[0] != 0);
                    pd.is_fill = (fp->check[1] != 0);

                    current_paths.push_back(pd);
                    selected_path = (int)current_paths.size() - 1;
                    needs_update = true;
                    needs_save = true;
                }
                else if (pt.x >= 170 && pt.x <= 240) {
                    if (current_paths.size() > 1 && selected_path >= 0 && selected_path < (int)current_paths.size()) {
                        current_paths.erase(current_paths.begin() + selected_path);
                        selected_path = 0;
                        SyncPathStyle(fp, current_paths.front());
                    } else if (current_paths.size() == 1) {
                        current_paths[0].pts.clear();
                    }
                    needs_update = true;
                    needs_save = true;
                }
            }

            if (!needs_update) {
                RECT rect; GetClientRect(hwndDlg, &rect);
                int w = rect.right - rect.left;
                int h = rect.bottom - rect.top;
                
                int btn_h = 50;
                int canvas_area_h = h - btn_h;
                if (canvas_area_h >= 10) {
                    double aspect = CanvasAspect();
                    double cw = w;
                    double ch = cw / aspect;
                    if (ch > canvas_area_h) {
                        ch = canvas_area_h;
                        cw = ch * aspect;
                    }
                    double ox = (w - cw) / 2.0;
                    double oy = btn_h + (canvas_area_h - ch) / 2.0;

                    if (cw > 0.0 && ch > 0.0) {
                        double nx = (pt.x - ox - cw / 2.0) / cw;
                        double ny = (pt.y - oy - ch / 2.0) / cw;

                        if (uMsg == WM_LBUTTONDOWN) {
                            g_dragging_idx = -1;
                            bool hit = false;
                            for (int pidx = (int)current_paths.size() - 1; pidx >= 0; --pidx) {
                                for (int i = 0; i < (int)current_paths[pidx].pts.size(); ++i) {
                                    double px = ox + cw / 2.0 + current_paths[pidx].pts[i].x * cw;
                                    double py = oy + ch / 2.0 + current_paths[pidx].pts[i].y * cw;
                                    double dx = px - pt.x;
                                    double dy = py - pt.y;
                                    if (dx * dx + dy * dy <= 20.0 * 20.0) { 
                                        if (selected_path != pidx) {
                                            selected_path = pidx;
                                            SyncPathStyle(fp, current_paths[pidx]);
                                        }
                                        g_dragging_idx = i;
                                        hit = true;
                                        break;
                                    }
                                }
                                if (hit) break;
                            }
                            
                            if (!hit && pt.x >= ox && pt.x <= ox + cw && pt.y >= oy && pt.y <= oy + ch) {
                                if (selected_path < 0 || selected_path >= (int)current_paths.size()) {
                                    PathData pd;
                                    pd.type = PATH_CURVE;
                                    pd.size = fp->track[0];
                                    pd.r = fp->track[1]; pd.g = fp->track[2]; pd.b = fp->track[3];
                                    pd.is_round = (fp->check[0] != 0);
                                    pd.is_fill = (fp->check[1] != 0);
                                    current_paths.push_back(pd);
                                    selected_path = (int)current_paths.size() - 1;
                                }
                                current_paths[selected_path].pts.push_back({nx, ny});
                                g_dragging_idx = (int)current_paths[selected_path].pts.size() - 1;
                                needs_update = true;
                                needs_save = true;
                            } else if (hit) {
                                needs_update = true;
                            }
                        } 
                        else if (uMsg == WM_MOUSEMOVE) {
                            if (g_dragging_idx != -1 && selected_path >= 0 && selected_path < (int)current_paths.size()) {
                                current_paths[selected_path].pts[g_dragging_idx].x = nx;
                                current_paths[selected_path].pts[g_dragging_idx].y = ny;
                                needs_update = true;
                            }
                        } 
                        else if (uMsg == WM_LBUTTONUP) {
                            if (g_dragging_idx != -1) {
                                g_dragging_idx = -1;
                                needs_update = true;
                                needs_save = true;
                            }
                        }
                        else if (uMsg == WM_RBUTTONDOWN) {
                            for (int pidx = 0; pidx < (int)current_paths.size(); ++pidx) {
                                bool deleted = false;
                                for (auto it = current_paths[pidx].pts.begin(); it != current_paths[pidx].pts.end(); ++it) {
                                    double px = ox + cw / 2.0 + it->x * cw;
                                    double py = oy + ch / 2.0 + it->y * cw;
                                    double dx = px - pt.x;
                                    double dy = py - pt.y;
                                    if (dx * dx + dy * dy <= 20.0 * 20.0) {
                                        current_paths[pidx].pts.erase(it);
                                        deleted = true;
                                        selected_path = pidx;
                                        SyncPathStyle(fp, current_paths[pidx]);
                                        needs_update = true;
                                        needs_save = true;
                                        break;
                                    }
                                }
                                if (deleted) break;
                            }
                        }
                    }
                }
            }

            if (needs_save) SaveDatabase();
            lock.unlock();
            if (uMsg == WM_LBUTTONDOWN && needs_update) SetCapture(hwndDlg);
            if (needs_update) {
                InvalidateRect(hwndDlg, NULL, FALSE);
                UpdateWindow(hwndDlg);
                
                if (fp->exfunc && fp->exfunc->filter_window_update) {
                    fp->exfunc->filter_window_update(fp);
                }

                RefreshLayerPreview(fp);
                if (needs_save) {
                    // AviUtl に変更を通知する。
                    if (fp->hwnd) {
                        SendMessage(fp->hwnd, WM_COMMAND, MAKEWPARAM(0, EN_CHANGE), 0);
                    }
                }
            }
            
            if (uMsg == WM_MOUSEMOVE && g_dragging_idx == -1) {
                return FALSE;
            }
            return TRUE;
        }

        case WM_CLOSE:
            ShowWindow(hwndDlg, SW_HIDE);
            if (fp) {
                fp->check[2] = 0;
                g_last_show_check = 0;
                if (fp->exfunc && fp->exfunc->filter_window_update) {
                    fp->exfunc->filter_window_update(fp);
                }
            }
            return TRUE;
    }
    return FALSE;
}

BOOL func_init(FILTER *fp) {
    wchar_t exe[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (length && length < ARRAYSIZE(exe)) {
        const auto root = std::filesystem::path(exe).parent_path();
        g_database_path = root / L"path_draw_save.dat";
        g_database_lock = CreateFileW((root / L"path_draw_save.lock").c_str(),
            GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        g_database_valid = LoadDatabase(g_database_path);
    }
    return TRUE;
}

BOOL func_exit(FILTER *fp) {
    if (g_hwndDlg && IsWindow(g_hwndDlg)) {
        DestroyWindow(g_hwndDlg);
    }
    g_hwndDlg = NULL;
    if (g_database_lock != INVALID_HANDLE_VALUE) CloseHandle(g_database_lock);
    g_database_lock = INVALID_HANDLE_VALUE;
    return TRUE;
}

BOOL func_update(FILTER *fp, int status) {
    if (g_syncing_ui) return TRUE;
    // 拡張編集等で別のオブジェクトが選択された場合の切り替え処理
    const bool filter_changed = g_last_fp != fp;
    if (filter_changed) {
        g_last_fp = fp;
        g_last_show_check = -1; // 強制的に表示状態を再評価
        if (g_hwndDlg) {
            SetWindowLongPtr(g_hwndDlg, DWLP_USER, (LONG_PTR)fp);
            InvalidateRect(g_hwndDlg, NULL, FALSE);
        }
    }

    // 拡張編集の「Show Canvas」チェックボックスの監視 (常時監視方式)
    if (fp->check[2] != g_last_show_check) {
        g_last_show_check = fp->check[2];
        if (fp->check[2]) {
            if (!g_hwndDlg || !IsWindow(g_hwndDlg)) {
                g_hwndDlg = CreateDialogParam(fp->dll_hinst, MAKEINTRESOURCE(100), NULL, DialogProc, (LPARAM)fp);
            }
            if (g_hwndDlg) {
                SetWindowLongPtr(g_hwndDlg, DWLP_USER, (LONG_PTR)fp);
                ShowWindow(g_hwndDlg, SW_SHOW);
                SetForegroundWindow(g_hwndDlg);
            }
        } else {
            if (g_hwndDlg && IsWindowVisible(g_hwndDlg)) {
                ShowWindow(g_hwndDlg, SW_HIDE);
            }
        }
    }

    // 拡張編集の「New / Clear」チェックボックスの監視 (ボタン的挙動)
    if (fp->check[3]) {
        fp->check[3] = 0; // 自動でチェックを外す
        std::unique_lock<std::mutex> lock(g_db_mutex);
        int new_id = GenerateNewID(fp->track[4]);
        if (!new_id) return TRUE;
        fp->track[4] = new_id;

        g_db[new_id].clear();
        g_sel_map[new_id] = 0;

        SaveDatabase();
        lock.unlock();
        if (g_hwndDlg && IsWindowVisible(g_hwndDlg)) InvalidateRect(g_hwndDlg, NULL, FALSE);
        if (fp->exfunc) fp->exfunc->filter_window_update(fp);
        if (fp->hwnd) SendMessage(fp->hwnd, WM_COMMAND, MAKEWPARAM(0, EN_CHANGE), 0);
    }

    int current_id = fp->track[4];
    const bool data_changed = g_last_data_id != current_id;
    g_last_data_id = current_id;
    if (current_id == 0) return TRUE;

    std::unique_lock<std::mutex> lock(g_db_mutex);
    const auto entry = g_db.find(current_id);
    if (entry == g_db.end()) return TRUE;
    auto& current_paths = entry->second;
    int selected_path = g_sel_map[current_id];

    // ExEdit can replace all track values when switching objects.
    if (filter_changed || data_changed || status == FILTER_UPDATE_STATUS_TRACK + 4) {
        g_dragging_idx = -1;
        if (selected_path >= 0 && selected_path < (int)current_paths.size()) {
            SyncPathStyle(fp, current_paths[selected_path]);
        }
        if (g_hwndDlg) InvalidateRect(g_hwndDlg, nullptr, FALSE);
        return TRUE;
    }

    // UIスライダーの同期
    if (!g_syncing_ui && selected_path >= 0 && selected_path < (int)current_paths.size()) {
        bool changed = false;
        if (current_paths[selected_path].size != fp->track[0]) changed = true;
        if (current_paths[selected_path].r != fp->track[1]) changed = true;
        if (current_paths[selected_path].g != fp->track[2]) changed = true;
        if (current_paths[selected_path].b != fp->track[3]) changed = true;
        
        bool ui_round = (fp->check[0] != 0);
        bool ui_fill = (fp->check[1] != 0);
        
        if (current_paths[selected_path].is_round != ui_round) changed = true;
        if (current_paths[selected_path].is_fill != ui_fill) changed = true;

        if (changed) {
            current_paths[selected_path].size = fp->track[0];
            current_paths[selected_path].r = fp->track[1];
            current_paths[selected_path].g = fp->track[2];
            current_paths[selected_path].b = fp->track[3];
            current_paths[selected_path].is_round = ui_round;
            current_paths[selected_path].is_fill = ui_fill;

            SaveDatabase();
            lock.unlock();
            RefreshLayerPreview(fp);
            if (g_hwndDlg && IsWindowVisible(g_hwndDlg)) InvalidateRect(g_hwndDlg, NULL, FALSE);
            if (fp->hwnd) SendMessage(fp->hwnd, WM_COMMAND, MAKEWPARAM(0, EN_CHANGE), 0);
        }
    }
    return TRUE;
}

BOOL func_WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam, void *editp, FILTER *fp) {
    if (message == kRefreshLayer) return TRUE;
    if (message == WM_FILTER_INIT) {
        if (!g_hwndDlg || !IsWindow(g_hwndDlg)) {
            g_hwndDlg = CreateDialogParam(fp->dll_hinst, MAKEINTRESOURCE(100), hwnd, DialogProc, (LPARAM)fp);
        }
        return TRUE;
    }
    return FALSE;
}

#define TRACK_N 5
static TCHAR *track_name[]    = { (TCHAR*)"Size", (TCHAR*)"Color_R", (TCHAR*)"Color_G", (TCHAR*)"Color_B", (TCHAR*)"[Data ID]" };
static int    track_default[] = { 10, 255, 255, 255, 0 };
static int    track_s[]       = { 1, 0, 0, 0, 0 };
static int    track_e[]       = { 500, 255, 255, 255, 999999 };

#define CHECK_N 5
static TCHAR *check_name[]    = { (TCHAR*)"Round Cap", (TCHAR*)"Fill Inside", (TCHAR*)"Show Canvas", (TCHAR*)"New / Clear", (TCHAR*)"Layer Object Only" };
static int    check_default[] = { 1, 0, 0, 0, 0 };

FILTER_DLL filter = {
    FILTER_FLAG_EX_INFORMATION | FILTER_FLAG_MAIN_MESSAGE,
    0, 0,
    (TCHAR*)"Path Draw",
    TRACK_N, track_name, track_default, track_s, track_e,
    CHECK_N, check_name, check_default,
    func_proc,
    func_init,
    func_exit,
    func_update,
    func_WndProc,
    NULL, NULL,
    NULL,
    0,
    (TCHAR*)"Path Draw Pro"
};

EXTERN_C __declspec(dllexport) FILTER_DLL* GetFilterTable(void) {
    return &filter;
}