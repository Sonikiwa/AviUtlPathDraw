#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <vector>

#include <blend2d/blend2d.h>
#include "module2.h"
#include "plugin2.h"
#include "resource.h"

namespace {

constexpr int kMaxPoints = 1024;
constexpr int kMaxPaths = 128;
constexpr int kMaxScenePixels = 8192 * 8192;
constexpr uint32_t kPdpathMagic = 0x31504450; // PDP1
constexpr wchar_t kEffectName[] = L"PathDraw2";

enum PathFlags { Linear = 1, Round = 2, Fill = 4 };

struct Style {
    double width;
    uint32_t color;
    int flags;
};

struct Path {
    std::vector<BLPoint> points;
    Style style;
};

struct Request {
    int layer;
    int frame;
    int length;
    int scene;
    std::vector<Path> paths;
    const wchar_t* error = nullptr;
};

EDIT_HANDLE* editor;
HINSTANCE instance;

bool valid_style(const Style& style) {
    return std::isfinite(style.width) && style.width >= 0 && style.width <= 500 &&
           style.color <= 0xffffff && style.flags >= 0 && style.flags <= 7;
}

template<class T>
bool read_value(std::istream& input, T& value) {
    return !!input.read(reinterpret_cast<char*>(&value), sizeof(value));
}

bool read_pdpath(const std::filesystem::path& filename, std::vector<Path>& paths) {
    std::ifstream input(filename, std::ios::binary);
    uint32_t magic;
    int count;
    if (!read_value(input, magic) || magic != kPdpathMagic ||
        !read_value(input, count) || count < 1 || count > kMaxPaths) return false;

    int total_points = 0;
    for (int i = 0; i < count; ++i) {
        Path path;
        int type, points;
        uint8_t r, g, b, round, fill;
        if (!read_value(input, type) || (type != 0 && type != 1) ||
            !read_value(input, path.style.width) ||
            !read_value(input, r) || !read_value(input, g) || !read_value(input, b) ||
            !read_value(input, round) || round > 1 ||
            !read_value(input, fill) || fill > 1 ||
            !read_value(input, points) || points < 0 || points > kMaxPoints - total_points) {
            return false;
        }
        path.style.color = (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
        path.style.flags = (type ? Linear : 0) | (round ? Round : 0) | (fill ? Fill : 0);
        if (!valid_style(path.style)) return false;
        for (int j = 0; j < points; ++j) {
            BLPoint point;
            if (!read_value(input, point.x) || !read_value(input, point.y) ||
                !std::isfinite(point.x) || !std::isfinite(point.y) ||
                std::abs(point.x) > 10000 || std::abs(point.y) > 10000) return false;
            path.points.push_back(point);
        }
        total_points += points;
        if (points) paths.push_back(std::move(path));
    }
    return total_points > 0 && input.peek() == EOF && input.eof() && !input.bad();
}

std::string make_alias(const std::vector<Path>& paths, int scene_width) {
    std::ostringstream alias;
    alias.imbue(std::locale::classic());
    alias << "[Object]\n[Object.0]\neffect.name=PathDraw2\n";
    const auto& style = paths.front().style;
    alias << u8"線幅=" << std::fixed << std::setprecision(3) << style.width
          << u8"\n色=" << std::hex << std::setw(6) << std::setfill('0') << style.color << std::dec
          << u8"\n直線=" << !!(style.flags & Linear)
          << u8"\n丸端=" << !!(style.flags & Round)
          << u8"\n塗りつぶし=" << !!(style.flags & Fill)
          << u8"\n編集点=";
    const char* separator = "";
    for (const auto& path : paths) {
        for (const auto& point : path.points) {
            alias << separator << point.x * scene_width << ',' << point.y * scene_width;
            separator = ",";
        }
    }
    if (paths.size() > 1) {
        alias << u8"\n元のパス別設定を使う=1\n取り込んだパス=";
        for (const auto& path : paths) {
            alias << path.points.size() << ' ' << path.style.width << ' '
                  << path.style.color << ' ' << path.style.flags << ';';
        }
    }
    alias << u8"\n[Object.1]\neffect.name=標準描画\n";
    return alias.str();
}

void draw_path(BLContext& context, const std::vector<BLPoint>& points, const Style& style) {
    if (points.empty()) return;
    const BLRgba32 color(0xff000000u | style.color);
    if (points.size() == 1) {
        if (style.width > 0) {
            context.fill_circle(points.front().x, points.front().y, style.width / 2, color);
        }
        return;
    }
    BLPath path;
    path.move_to(points.front());
    for (size_t i = 0; i + 1 < points.size(); ++i) {
        const auto& a = points[i];
        const auto& b = points[i + 1];
        if (style.flags & Linear) {
            path.line_to(b);
        } else {
            const auto& prev = i == 0 ? a : points[i - 1];
            const auto& next = i + 2 == points.size() ? b : points[i + 2];
            path.cubic_to(a.x + (b.x - prev.x) / 6, a.y + (b.y - prev.y) / 6,
                          b.x - (next.x - a.x) / 6, b.y - (next.y - a.y) / 6,
                          b.x, b.y);
        }
    }
    if (points.size() > 2 && (style.flags & Fill)) {
        context.fill_path(path, color);
    }
    if (style.width > 0) {
        context.set_stroke_width(style.width);
        context.set_stroke_caps(style.flags & Round ? BL_STROKE_CAP_ROUND : BL_STROKE_CAP_BUTT);
        context.set_stroke_join(style.flags & Round ? BL_STROKE_JOIN_ROUND : BL_STROKE_JOIN_MITER_CLIP);
        context.stroke_path(path, color);
    }
}

bool get_paths(SCRIPT_MODULE_PARAM* p, std::vector<Path>& result) {
    const int coordinate_count = p->get_param_array_num(2);
    if (coordinate_count < 0 || coordinate_count % 2 || coordinate_count > kMaxPoints * 2) return false;
    const int count = coordinate_count / 2;
    const Style common{p->get_param_double(5), static_cast<uint32_t>(p->get_param_int(6)), p->get_param_int(7)};
    if (!valid_style(common)) return false;

    const char* metadata = p->get_param_string(3);
    if (!metadata || !*metadata) {
        result.push_back({std::vector<BLPoint>(count), common});
    } else {
        const bool preserve_styles = p->get_param_int(4) != 0;
        std::istringstream input(metadata);
        input.imbue(std::locale::classic());
        int remaining = count;
        while (input.peek() != EOF) {
            int length;
            char delimiter;
            Style style;
            if (result.size() >= kMaxPaths ||
                !(input >> length >> style.width >> style.color >> style.flags >> delimiter) ||
                delimiter != ';' || length < 1 || length > remaining || !valid_style(style)) return false;
            result.push_back({std::vector<BLPoint>(length), preserve_styles ? style : common});
            remaining -= length;
        }
        if (remaining) return false;
    }
    int index = 0;
    for (auto& path : result) {
        for (auto& point : path.points) {
            point.x = p->get_param_array_double(2, index++);
            point.y = p->get_param_array_double(2, index++);
            if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
                std::abs(point.x) > 100000000 || std::abs(point.y) > 100000000) return false;
        }
    }
    return true;
}

void render(SCRIPT_MODULE_PARAM* p) {
    try {
        const int width = p->get_param_int(0), height = p->get_param_int(1);
        std::vector<Path> paths;
        if (width < 1 || height < 1 || width > kMaxScenePixels / height || !get_paths(p, paths)) {
            p->set_error(u8"Path Draw 2: 編集点または画面サイズの値が範囲外です。");
            return;
        }

        // Lua uploads this thread's pixels immediately with obj.putpixeldata.
        static thread_local std::vector<uint32_t> pixels;
        pixels.resize(size_t(width) * height);
        BLImage image;
        BLContext context;
        if (image.create_from_data(width, height, BL_FORMAT_PRGB32, pixels.data(), intptr_t(width) * 4) ||
            context.begin(image)) {
            p->set_error(u8"Path Draw 2: 描画用バッファを確保できませんでした。");
            return;
        }
        context.clear_all();
        context.translate(width * 0.5, height * 0.5);
        for (const auto& path : paths) draw_path(context, path.points, path.style);
        context.end();

        // Blend2D uses premultiplied alpha. putpixeldata expects straight BGRA.
        for (auto& pixel : pixels) {
            const auto alpha = pixel >> 24;
            if (alpha == 0 || alpha == 255) continue;
            uint32_t straight = alpha << 24;
            for (int shift = 0; shift <= 16; shift += 8) {
                const uint32_t value = (pixel >> shift) & 255;
                straight |= std::min(255u, (value * 255 + alpha / 2) / alpha) << shift;
            }
            pixel = straight;
        }
        p->push_result_data(pixels.data());
    } catch (const std::exception&) {
        p->set_error(u8"Path Draw 2: 描画に失敗しました。");
    }
}

SCRIPT_MODULE_FUNCTION functions[] = {{L"render", render}, {nullptr, nullptr}};
SCRIPT_MODULE_TABLE module{L"Path Draw 2 renderer", functions};

INT_PTR CALLBACK placement_dialog(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        const auto& request = *reinterpret_cast<Request*>(lparam);
        SetWindowLongPtrW(window, DWLP_USER, lparam);
        SetDlgItemInt(window, IDC_LAYER, request.layer + 1, FALSE);
        SetDlgItemInt(window, IDC_START, request.frame + 1, FALSE);
        SetDlgItemInt(window, IDC_LENGTH, request.length, FALSE);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == IDCANCEL) {
        EndDialog(window, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wparam) != IDOK) return FALSE;

    auto& request = *reinterpret_cast<Request*>(GetWindowLongPtrW(window, DWLP_USER));
    BOOL layer_ok, frame_ok, length_ok;
    const auto layer = GetDlgItemInt(window, IDC_LAYER, &layer_ok, FALSE);
    const auto frame = GetDlgItemInt(window, IDC_START, &frame_ok, FALSE);
    const auto length = GetDlgItemInt(window, IDC_LENGTH, &length_ok, FALSE);
    constexpr auto max_int = static_cast<unsigned>(std::numeric_limits<int>::max());
    if (!layer_ok || !frame_ok || !length_ok || !layer || !frame || !length ||
        layer > max_int || frame > max_int || length > max_int - frame + 1) {
        MessageBoxW(window, L"レイヤー、開始フレーム、長さを正の整数で入力してください。",
                    L"Path Draw 2", MB_OK | MB_ICONWARNING);
        return TRUE;
    }
    request.layer = static_cast<int>(layer - 1);
    request.frame = static_cast<int>(frame - 1);
    request.length = static_cast<int>(length);
    EndDialog(window, IDOK);
    return TRUE;
}

void place_object(void* context, EDIT_SECTION* edit) {
    auto& request = *static_cast<Request*>(context);
    if (edit->info->width <= 0 || edit->info->scene_id != request.scene) {
        request.error = L"シーンが切り替わりました。配置をやり直してください。";
        return;
    }
    std::string alias;
    try {
        alias = make_alias(request.paths, edit->info->width);
    } catch (const std::exception&) {
        request.error = L"配置用のパスデータを作成できませんでした。";
        return;
    }
    const auto object = edit->create_object_from_alias(alias.c_str(), request.layer, request.frame, request.length);
    if (!object) {
        request.error = L"指定位置に配置できませんでした。レイヤーとフレーム範囲の空き、PathDraw2.obj2 の読み込みを確認してください。";
        return;
    }
    const auto actual = edit->get_object_layer_frame(object);
    if (actual.layer != request.layer || actual.start != request.frame ||
        actual.end != request.frame + (request.length - 1) ||
        edit->count_object_effect(object, kEffectName) != 1) {
        edit->delete_object(object);
        request.error = L"指定したレイヤーとフレーム範囲に配置できませんでした。";
        return;
    }
    edit->set_cursor_layer_frame(request.layer, request.frame);
    edit->set_focus_object(object);
}

bool choose_pdpath(HWND owner, std::vector<Path>& paths) {
    wchar_t filename[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"Path Draw (*.pdpath)\0*.pdpath\0";
    dialog.lpstrTitle = L"Path Draw の編集点を取り込む";
    dialog.lpstrFile = filename;
    dialog.nMaxFile = ARRAYSIZE(filename);
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) {
        if (CommDlgExtendedError()) MessageBoxW(owner, L"ファイル選択画面を開けませんでした。", L"Path Draw 2", MB_OK | MB_ICONERROR);
        return false;
    }
    if (read_pdpath(filename, paths)) return true;
    MessageBoxW(owner, L".pdpath を読み込めませんでした。編集点 1024 個・パス 128 本までの空でないファイルを指定してください。",
                L"Path Draw 2", MB_OK | MB_ICONERROR);
    return false;
}

void show_placement(bool import) {
    const HWND owner = editor->get_host_app_window();
    try {
        EDIT_INFO info{};
        editor->get_edit_info(&info, sizeof(info));
        if (info.width <= 0 || info.height <= 0) {
            MessageBoxW(owner, L"プロジェクトを開いてから配置してください。", L"Path Draw 2", MB_OK | MB_ICONINFORMATION);
            return;
        }
        const int duration = info.rate > 0 && info.scale > 0
            ? std::max(1, static_cast<int>(std::lround(double(info.rate) / info.scale))) : 30;
        Request request{std::max(0, info.layer), std::max(0, info.frame), duration, info.scene_id, {}};
        if (import) {
            if (!choose_pdpath(owner, request.paths)) return;
        } else {
            const double bend = std::min(0.12, 0.35 * info.height / info.width);
            request.paths.push_back({{{-0.22, bend * 0.7}, {0, -bend}, {0.22, bend * 0.7}},
                                     {12, 0x20d4eb, Round}});
        }
        const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_PLACE_PATH), owner,
                                             placement_dialog, reinterpret_cast<LPARAM>(&request));
        if (result == -1) {
            MessageBoxW(owner, L"配置画面を開けませんでした。", L"Path Draw 2", MB_OK | MB_ICONERROR);
        } else if (result == IDOK) {
            if (!editor->call_edit_section_param(&request, place_object)) {
                request.error = L"出力中などのため、編集できませんでした。";
            }
            if (request.error) MessageBoxW(owner, request.error, L"Path Draw 2", MB_OK | MB_ICONWARNING);
        }
    } catch (const std::exception&) {
        MessageBoxW(owner, L"パスを配置できませんでした。", L"Path Draw 2", MB_OK | MB_ICONERROR);
    }
}

} // namespace

extern "C" __declspec(dllexport) DWORD RequiredVersion() {
    return 2003500;
}

extern "C" __declspec(dllexport) void RegisterPlugin(HOST_APP_TABLE* host) {
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&RegisterPlugin), &instance);
    editor = host->create_edit_handle();
    host->set_plugin_information(L"Path Draw 2 / レイヤー上のベジェ曲線");
    host->register_script_module(&module);
    host->register_edit_menu_param(L"Path Draw 2\\ベジェ曲線を配置...", nullptr,
        [](void*) { show_placement(false); });
    host->register_edit_menu_param(L"Path Draw 2\\.pdpath を取り込んで配置...", nullptr,
        [](void*) { show_placement(true); });
}
