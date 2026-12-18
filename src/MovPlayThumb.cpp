// MovPlayThumb - エクスプローラーのサムネイルを MovPlay 同梱の FFmpeg で作る。
// 透過のある動画は PNG と同じく本物の透過で返す（半透明の影は不透明に見えないよう補正する）。
// 設定と FFmpeg の場所は HKCU\Software\MovPlay（セットアップが MovPlay.ps1 の値を書き込む）。
//
// Icaros と同じ仕組み: Windows が渡すデータの流れ（IInitializeWithStream）を FFmpeg のライブラリで直接読む。
// エクスプローラーはサムネイル作りを別の補助プロセス（COM Surrogate）で行うので、パスが無くても動く必要がある。
// 以前は ffprobe.exe / ffmpeg.exe を動画ごとに 2〜4 回起動していたが、今は 1 回開いて使い回す（軽量化）。
// 取り出すコマ・縮小・色の変換は、以前の ffmpeg コマンドと同じ手順（同じフィルター）で行い、見た目を変えない。

#include <windows.h>
#include <thumbcache.h>
#include <shlwapi.h>
#include <new>
#include <string>
#include <vector>
#include <cmath>
#include <cstdio>
#include <utility>
#include <cstdarg>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
}

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")

// {6B1F3D2A-8C4E-4F7A-9B51-2D7E0C9A4F13}
static const CLSID CLSID_MovPlayThumb = { 0x6b1f3d2a, 0x8c4e, 0x4f7a, { 0x9b, 0x51, 0x2d, 0x7e, 0x0c, 0x9a, 0x4f, 0x13 } };
static LONG g_refModule = 0;

struct Settings {
    std::wstring ffmpeg, ffprobe;
    DWORD shadowPower10 = 40;    // 影の補正（×10。40 = 不透明度の 4 乗）
    DWORD shadowLuma = 80;       // この明るさ未満の半透明部分を影とみなす
    DWORD shadowRatioPct = 50;   // 半透明部分のうち影がこの割合（%）以上なら補正する
    DWORD offsetPct = 50;        // 動画のどの位置のコマを使うか（%）
    DWORD timeoutMs = 15000;     // 1 か所のコマを取り出すのにかけてよい最大時間
};

static DWORD ReadDword(HKEY k, const wchar_t* name, DWORD def) {
    DWORD v = 0, sz = sizeof(v), type = 0;
    return RegQueryValueExW(k, name, nullptr, &type, (BYTE*)&v, &sz) == ERROR_SUCCESS && type == REG_DWORD ? v : def;
}
static std::wstring ReadString(HKEY k, const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD sz = sizeof(buf) - sizeof(wchar_t), type = 0;
    return RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && type == REG_SZ ? buf : L"";
}

static Settings LoadSettings() {
    Settings s;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MovPlay", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        s.ffmpeg = ReadString(k, L"FFmpeg");
        s.ffprobe = ReadString(k, L"FFprobe");
        const std::pair<const wchar_t*, DWORD*> values[] = {
            { L"ShadowPower10", &s.shadowPower10 }, { L"ShadowLuma", &s.shadowLuma }, { L"ShadowRatioPct", &s.shadowRatioPct },
            { L"OffsetPct", &s.offsetPct }, { L"TimeoutMs", &s.timeoutMs },
        };
        for (auto& v : values) *v.second = ReadDword(k, v.first, *v.second);
        RegCloseKey(k);
    }
#ifdef _M_IX86
    // Resolve helpers next to this x86 DLL when tested beside an existing x64 install.
    HMODULE module=nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&g_refModule), &module)) {
        wchar_t path[MAX_PATH]={};
        DWORD n=GetModuleFileNameW(module,path,MAX_PATH);
        if (n && n<MAX_PATH) {
            std::wstring base=path;
            base=base.substr(0,base.find_last_of(L'\\')+1)+L"ffmpeg\\";
            s.ffmpeg=base+L"ffmpeg.exe";
            s.ffprobe=base+L"ffprobe.exe";
        }
    }
#endif
    if (s.shadowPower10 == 0) s.shadowPower10 = 10;
    if (s.offsetPct > 95) s.offsetPct = 50;
    return s;
}

// 調査用の記録（HKCU\Software\MovPlay の ThumbLog にファイルのパスがあるときだけ書く。ふだんは何もしない）
static void Log(const wchar_t* fmt, ...) {
    static wchar_t path[MAX_PATH] = {};
    static LONG state = 0;   // 0 = 未確認, 1 = 書く, 2 = 書かない
    if (state == 0) {
#ifdef MOVPLAY_ATTACH_PROBE
        wcscpy_s(path, L"C:\\Users\\Public\\movplay_probe.log"); InterlockedExchange(&state, 1);
#endif
    }
    if (state == 0) {
        HKEY k = nullptr; DWORD sz = sizeof(path) - sizeof(wchar_t), type = 0;
        bool on = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MovPlay", 0, KEY_READ, &k) == ERROR_SUCCESS &&
                  (RegQueryValueExW(k, L"ThumbLog", nullptr, &type, (BYTE*)path, &sz) == ERROR_SUCCESS && type == REG_SZ && path[0]);
        if (k) RegCloseKey(k);
        InterlockedExchange(&state, on ? 1 : 2);
    }
    if (state != 1) return;
    wchar_t msg[1024]; va_list ap; va_start(ap, fmt); _vsnwprintf_s(msg, _TRUNCATE, fmt, ap); va_end(ap);
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t line[1400];
    swprintf_s(line, L"%02d:%02d:%02d.%03d pid=%lu tid=%lu %s | %s\r\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), wcsrchr(exe, L'\\') ? wcsrchr(exe, L'\\') + 1 : exe, msg);
    char u8[4096]; int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, sizeof(u8), nullptr, nullptr);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, u8, n > 0 ? n - 1 : 0, &w, nullptr); CloseHandle(h); }
}
// ===== FFmpeg のライブラリ（同梱の ffmpeg フォルダーから必要になったときに 1 回だけ読む）=====
#define AV_FUNCS(X) \
    X(avformat_alloc_context) X(avformat_open_input) X(avformat_find_stream_info) X(avformat_close_input) \
    X(avformat_seek_file) X(av_read_frame) X(av_guess_sample_aspect_ratio) X(avio_alloc_context) X(avio_context_free) \
    X(avcodec_find_decoder) X(avcodec_find_decoder_by_name) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) \
    X(avcodec_open2) X(avcodec_send_packet) X(avcodec_receive_frame) X(avcodec_flush_buffers) X(avcodec_free_context) \
    X(avcodec_descriptor_get) X(av_packet_alloc) X(av_packet_free) X(av_packet_unref) X(av_packet_side_data_get) \
    X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_frame_get_side_data) X(av_display_rotation_get) \
    X(av_malloc) X(av_freep) X(av_log_set_level) X(av_opt_set) X(av_dict_get) X(av_dict_set) X(av_dict_free) \
    X(av_compare_ts) X(av_strdup) \
    X(avfilter_graph_alloc) X(avfilter_graph_free) X(avfilter_get_by_name) X(avfilter_graph_alloc_filter) \
    X(avfilter_init_dict) X(avfilter_graph_create_filter) X(avfilter_graph_parse_ptr) X(avfilter_inout_alloc) \
    X(avfilter_inout_free) X(avfilter_graph_config) X(av_buffersrc_parameters_alloc) X(av_buffersrc_parameters_set) \
    X(av_buffersrc_add_frame_flags) X(av_buffersink_get_frame)

struct AV {
#define X(name) decltype(&::name) name = nullptr;
    AV_FUNCS(X)
#undef X
    bool ok = false;
};
static AV g_av;
static INIT_ONCE g_avOnce = INIT_ONCE_STATIC_INIT;
static std::wstring g_avDir;

static BOOL CALLBACK LoadAV(PINIT_ONCE, PVOID, PVOID*) {
    // 依存する DLL（libvpx など）も同じフォルダーから読む。一度読んだら最後まで持ち続ける
    const wchar_t* names[] = { L"avutil-60.dll", L"avcodec-62.dll", L"avformat-62.dll", L"avfilter-11.dll" };
    HMODULE mods[4] = {};
    for (int i = 0; i < 4; i++) {
        mods[i] = LoadLibraryExW((g_avDir + names[i]).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mods[i]) return TRUE;
    }
    bool all = true;
#define X(name) if (!all) {} else if (!(g_av.name = (decltype(&::name))FindFunc(mods, #name))) all = false;
    struct L { static FARPROC FindFunc(HMODULE* m, const char* n) { for (int i = 0; i < 4; i++) if (FARPROC f = GetProcAddress(m[i], n)) return f; return nullptr; } };
#define FindFunc L::FindFunc
    AV_FUNCS(X)
#undef FindFunc
#undef X
    if (all) { g_av.av_log_set_level(AV_LOG_QUIET); g_av.ok = true; }
    return TRUE;
}
static bool EnsureAV(const Settings& s) {
    if (g_av.ok) return true;
    // 初回だけ: FFmpeg の場所（設定の ffmpeg.exe と同じフォルダー）
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);
    if (g_avDir.empty()) {
        // まずこの DLL の隣の ffmpeg フォルダー（Program Files に置いたとき、Windows の補助プロセスはそこからしか読めない）
        HMODULE self = nullptr;
        wchar_t me[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&g_refModule), &self) &&
            GetModuleFileNameW(self, me, MAX_PATH) && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            std::wstring dir = me;
            dir = dir.substr(0, dir.find_last_of(L'\\') + 1) + L"ffmpeg\\";
            if (GetFileAttributesW((dir + L"avutil-60.dll").c_str()) != INVALID_FILE_ATTRIBUTES) g_avDir = dir;
        }
        // なければ設定の ffmpeg.exe と同じフォルダー
        if (g_avDir.empty() && !s.ffmpeg.empty()) g_avDir = s.ffmpeg.substr(0, s.ffmpeg.find_last_of(L'\\') + 1);
    }
    ReleaseSRWLockExclusive(&lock);
    InitOnceExecuteOnce(&g_avOnce, LoadAV, nullptr, nullptr);
    return g_av.ok;
}

// ===== Windows が渡すデータの流れ（IStream）を FFmpeg から読めるようにする =====
static int StreamRead(void* opaque, uint8_t* buf, int size) {
    ULONG got = 0;
    const HRESULT hr = static_cast<IStream*>(opaque)->Read(buf, (ULONG)size, &got);
    if (FAILED(hr)) return AVERROR(EIO);
    return got ? (int)got : AVERROR_EOF;
}
static int64_t StreamSeek(void* opaque, int64_t offset, int whence) {
    IStream* st = static_cast<IStream*>(opaque);
    if (whence & AVSEEK_SIZE) {
        STATSTG stat = {};
        return SUCCEEDED(st->Stat(&stat, STATFLAG_NONAME)) ? (int64_t)stat.cbSize.QuadPart : -1;
    }
    whence &= ~AVSEEK_FORCE;
    DWORD origin = whence == SEEK_CUR ? STREAM_SEEK_CUR : whence == SEEK_END ? STREAM_SEEK_END : STREAM_SEEK_SET;
    LARGE_INTEGER move; move.QuadPart = offset;
    ULARGE_INTEGER pos = {};
    return SUCCEEDED(st->Seek(move, origin, &pos)) ? (int64_t)pos.QuadPart : -1;
}
// 時間切れで FFmpeg の読み込みを打ち切る
static int Interrupt(void* opaque) { return GetTickCount64() > *static_cast<ULONGLONG*>(opaque); }

struct Probe {
    int w = 0, h = 0, rotate = 0;
    double sar = 1.0, duration = 0.0;
    std::string codec, format;
    bool vpxAlpha = false;
};

// 1 本の動画を開いたまま、何か所かのコマを取り出す
class Media {
    IStream* m_stream = nullptr;
    AVIOContext* m_io = nullptr;
    AVFormatContext* m_fmt = nullptr;
    AVCodecContext* m_dec = nullptr;
    int m_index = -1;
    ULONGLONG m_deadline = 0;
public:
    Probe probe;
    ~Media() {
        if (m_dec) g_av.avcodec_free_context(&m_dec);
        if (m_fmt) g_av.avformat_close_input(&m_fmt);
        if (m_io) { g_av.av_freep(&m_io->buffer); g_av.avio_context_free(&m_io); }
        if (m_stream) m_stream->Release();
    }
    // 以前の ffprobe -select_streams v:0 -show_entries ... と同じ値を読む
    bool Open(IStream* stream, DWORD timeoutMs) {
        m_stream = stream; m_stream->AddRef();
        LARGE_INTEGER zero = {}; m_stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        const int bufSize = 1 << 16;
        uint8_t* buf = (uint8_t*)g_av.av_malloc(bufSize);
        if (!buf) return false;
        m_io = g_av.avio_alloc_context(buf, bufSize, 0, m_stream, StreamRead, nullptr, StreamSeek);
        if (!m_io) { g_av.av_freep(&buf); return false; }
        m_fmt = g_av.avformat_alloc_context();
        if (!m_fmt) return false;
        m_fmt->pb = m_io;
        m_fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        m_deadline = GetTickCount64() + timeoutMs;
        m_fmt->interrupt_callback.callback = Interrupt;
        m_fmt->interrupt_callback.opaque = &m_deadline;
        if (g_av.avformat_open_input(&m_fmt, nullptr, nullptr, nullptr) < 0) { m_fmt = nullptr; return false; }
        if (g_av.avformat_find_stream_info(m_fmt, nullptr) < 0) return false;
        for (unsigned i = 0; i < m_fmt->nb_streams; i++)
            if (m_fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { m_index = (int)i; break; }
        if (m_index < 0) return false;
        AVStream* st = m_fmt->streams[m_index];
        const AVCodecParameters* par = st->codecpar;
        probe.w = par->width;
        probe.h = par->height;
        if (const AVCodecDescriptor* d = g_av.avcodec_descriptor_get(par->codec_id)) probe.codec = d->name;
        if (m_fmt->duration != AV_NOPTS_VALUE) {
            // ffprobe は「秒.6 桁」で出していた。同じ値にそろえる
            char t[64]; sprintf_s(t, "%f", m_fmt->duration / 1000000.0);
            probe.duration = atof(t);
        }
        probe.format = m_fmt->iformat->name;
        if (const AVPacketSideData* sd = g_av.av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX))
            probe.rotate = (int)g_av.av_display_rotation_get((const int32_t*)sd->data);
        if (const AVDictionaryEntry* e = g_av.av_dict_get(st->metadata, "alpha_mode", nullptr, 0))
            probe.vpxAlpha = strcmp(e->value, "1") == 0;
        const AVRational sar = g_av.av_guess_sample_aspect_ratio(m_fmt, st, nullptr);
        if (sar.num > 0 && sar.den > 0) probe.sar = (double)sar.num / sar.den;
        return probe.w > 0 && probe.h > 0;
    }

    // 以前の「ffmpeg -ss 秒 -i 動画 -map 0:v:0 -frames:v 1 -vf scale=W:H:flags=area,setsar=1,format=bgra -f rawvideo -」と同じ 1 コマ
    bool Grab(const wchar_t* ssText, int tw, int th, DWORD timeoutMs, std::vector<BYTE>& out) {
        m_deadline = GetTickCount64() + timeoutMs;
        AVStream* st = m_fmt->streams[m_index];
        if (!m_dec) {
            const AVCodec* codec = nullptr;
            if (probe.vpxAlpha && probe.codec == "vp9") codec = g_av.avcodec_find_decoder_by_name("libvpx-vp9");
            else if (probe.vpxAlpha && probe.codec == "vp8") codec = g_av.avcodec_find_decoder_by_name("libvpx");
            if (!codec) codec = g_av.avcodec_find_decoder(st->codecpar->codec_id);
            if (!codec) return false;
            m_dec = g_av.avcodec_alloc_context3(codec);
            if (!m_dec || g_av.avcodec_parameters_to_context(m_dec, st->codecpar) < 0) return false;
            m_dec->pkt_timebase = st->time_base;
            // MPEG-TS / MPEG-PS は途中から読むと崩れたコマが出るので、キーフレームだけを使う（以前の -skip_frame nokey）
            if (probe.format.find("mpegts") != std::string::npos || probe.format == "mpeg") m_dec->skip_frame = AVDISCARD_NONKEY;
            AVDictionary* opts = nullptr;
            g_av.av_dict_set(&opts, "threads", "auto", 0);
            const int r = g_av.avcodec_open2(m_dec, codec, &opts);
            g_av.av_dict_free(&opts);
            if (r < 0) return false;
        } else {
            g_av.avcodec_flush_buffers(m_dec);
        }

        // ffmpeg コマンドと同じシーク: 動画の開始時刻を足し、B フレームのある形式は少し手前から読む
        const int64_t ss = llround(wcstod(ssText, nullptr) * 1000000.0);
        int64_t target = ss;
        if (m_fmt->start_time != AV_NOPTS_VALUE) target += m_fmt->start_time;
        int64_t seekTs = target;
        if (!(m_fmt->iformat->flags & AVFMT_SEEK_TO_PTS)) {
            for (unsigned i = 0; i < m_fmt->nb_streams; i++)
                if (m_fmt->streams[i]->codecpar->video_delay) { seekTs -= 3 * AV_TIME_BASE / 23; break; }
        }
        g_av.avformat_seek_file(m_fmt, -1, INT64_MIN, seekTs, seekTs, 0);

        AVPacket* pkt = g_av.av_packet_alloc();
        AVFrame* frame = g_av.av_frame_alloc();
        bool got = false, eof = false;
        const AVRational us = { 1, AV_TIME_BASE };
        while (pkt && frame && !got && GetTickCount64() <= m_deadline) {
            int r = g_av.avcodec_receive_frame(m_dec, frame);
            if (r == 0) {
                // 指定位置より前のコマは使わない（ffmpeg コマンドの正確なシークと同じ）
                const int64_t pts = frame->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE && g_av.av_compare_ts(pts, st->time_base, target, us) < 0) { g_av.av_frame_unref(frame); continue; }
                got = Convert(frame, tw, th, out);
                g_av.av_frame_unref(frame);
                if (!got) break;
                continue;
            }
            if (r != AVERROR(EAGAIN) || eof) break;
            r = g_av.av_read_frame(m_fmt, pkt);
            if (r < 0) { eof = true; g_av.avcodec_send_packet(m_dec, nullptr); continue; }
            if (pkt->stream_index == m_index) g_av.avcodec_send_packet(m_dec, pkt);
            g_av.av_packet_unref(pkt);
        }
        g_av.av_frame_free(&frame);
        g_av.av_packet_free(&pkt);
        return got;
    }

private:
    // ffmpeg コマンドが作っていたのと同じフィルター（自動回転 → 縮小 → BGRA）を通す
    bool Convert(AVFrame* frame, int tw, int th, std::vector<BYTE>& out) {
        std::string chain;
        const AVFrameSideData* dm = g_av.av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
        if (dm) {
            const int32_t* m = (const int32_t*)dm->data;
            double theta = -round(g_av.av_display_rotation_get(m));
            theta -= 360 * floor(theta / 360 + 0.9 / 360);
            char buf[64];
            if (fabs(theta - 90) < 1.0) chain += m[3] > 0 ? "transpose=cclock_flip," : "transpose=clock,";
            else if (fabs(theta - 180) < 1.0) { if (m[0] < 0) chain += "hflip,"; if (m[4] < 0) chain += "vflip,"; }
            else if (fabs(theta - 270) < 1.0) chain += m[3] < 0 ? "transpose=clock_flip," : "transpose=cclock,";
            else if (fabs(theta) > 1.0) { sprintf_s(buf, "rotate=%f*PI/180,", theta); chain += buf; }
            else if (fabs(theta) < 1.0 && m[4] < 0) chain += "vflip,";
        }
        char tail[128];
        sprintf_s(tail, "scale=%d:%d:flags=area,setsar=1,format=bgra", tw, th);
        chain += tail;

        AVFilterGraph* graph = g_av.avfilter_graph_alloc();
        if (!graph) return false;
        bool ok = false;
        AVFilterContext *src = nullptr, *sink = nullptr;
        AVFilterInOut *in = nullptr, *outs = nullptr;
        do {
            g_av.av_opt_set(graph, "scale_sws_opts", "flags=bicubic", 0);   // ffmpeg コマンドの既定と同じ
            src = g_av.avfilter_graph_alloc_filter(graph, g_av.avfilter_get_by_name("buffer"), "in");
            if (!src) break;
            AVBufferSrcParameters* par = g_av.av_buffersrc_parameters_alloc();
            if (!par) break;
            par->format = frame->format;
            par->time_base = m_fmt->streams[m_index]->time_base;
            par->width = frame->width;
            par->height = frame->height;
            par->sample_aspect_ratio = frame->sample_aspect_ratio.den > 0 ? frame->sample_aspect_ratio : AVRational{ 0, 1 };
            par->color_space = frame->colorspace;
            par->color_range = frame->color_range;
            par->alpha_mode = frame->alpha_mode;
            const int pr = g_av.av_buffersrc_parameters_set(src, par);
            g_av.av_freep(&par);
            if (pr < 0 || g_av.avfilter_init_dict(src, nullptr) < 0) break;
            if (g_av.avfilter_graph_create_filter(&sink, g_av.avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph) < 0) break;
            outs = g_av.avfilter_inout_alloc();
            in = g_av.avfilter_inout_alloc();
            if (!outs || !in) break;
            outs->name = g_av.av_strdup("in"); outs->filter_ctx = src; outs->pad_idx = 0; outs->next = nullptr;
            in->name = g_av.av_strdup("out"); in->filter_ctx = sink; in->pad_idx = 0; in->next = nullptr;
            if (g_av.avfilter_graph_parse_ptr(graph, chain.c_str(), &in, &outs, nullptr) < 0) break;
            if (g_av.avfilter_graph_config(graph, nullptr) < 0) break;
            if (g_av.av_buffersrc_add_frame_flags(src, frame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) break;
            g_av.av_buffersrc_add_frame_flags(src, nullptr, 0);
            AVFrame* res = g_av.av_frame_alloc();
            if (!res) break;
            if (g_av.av_buffersink_get_frame(sink, res) >= 0 && res->width == tw && res->height == th && res->format == AV_PIX_FMT_BGRA) {
                out.resize((size_t)tw * th * 4);
                for (int y = 0; y < th; y++) memcpy(&out[(size_t)y * tw * 4], res->data[0] + (ptrdiff_t)y * res->linesize[0], (size_t)tw * 4);
                ok = true;
            }
            g_av.av_frame_free(&res);
        } while (false);
        g_av.avfilter_inout_free(&in);
        g_av.avfilter_inout_free(&outs);
        g_av.avfilter_graph_free(&graph);
        return ok;
    }
};

// 乗算済みの色を元の色に戻す（a は不透明度）
static void Unpremultiply(int& b, int& g, int& r, int a) {
    if (a == 0) { b = g = r = 0; return; }
    b = min(255, b * 255 / a); g = min(255, g * 255 / a); r = min(255, r * 255 / a);
}

// BGRA の画素からビットマップを作る。
// 透過のない動画はそのまま。透過のある動画は PNG のサムネイルと同じく本物の透過（乗算済みアルファ）で返し、
// エクスプローラーの背景がそのまま透けて見えるようにする。
// 半透明部分の多くが暗い色（影・墨など）なら「不透明度 ^ 4」で薄く見せ、影が不透明に見えないようにする。
// 明るい半透明（光・粒・紙吹雪など）は元の不透明度のまま描く。
static HBITMAP MakeBitmap(const BYTE* in, int w, int h, const Settings& s, bool* hasAlpha) {
    const size_t n = (size_t)w * h;
    bool anyAlpha = false;
    for (size_t i = 0; i < n && !anyAlpha; i++) anyAlpha = in[i * 4 + 3] != 255;
    *hasAlpha = anyAlpha;

    // 色の記録のしかたを見分ける。
    // 「乗算済み」（After Effects などの書き出しに多い）は、色が透明度で暗くしてあるので色の値が透明度を超えない。
    // 超える画素が 1 つでもあれば「ストレート」（色はそのまま）。
    bool premultiplied = false, shadow = false;
    if (anyAlpha) {
        bool semi = false, over = false;
        for (size_t i = 0; i < n && !over; i++) {
            const BYTE* p = in + i * 4;
            if (p[3] <= 8 || p[3] >= 250) continue;
            semi = true;
            over = p[0] > p[3] + 2 || p[1] > p[3] + 2 || p[2] > p[3] + 2;
        }
        premultiplied = semi && !over;

        // 影の判定: 半透明部分（不透明度で重み付け）のうち暗い色の割合
        double wsum = 0, dark = 0;
        for (size_t i = 0; i < n; i++) {
            const BYTE* p = in + i * 4;
            const int a = p[3];
            if (a <= 8 || a >= 250) continue;
            int b = p[0], g = p[1], r = p[2];
            if (premultiplied) Unpremultiply(b, g, r, a);
            wsum += a;
            if (0.299 * r + 0.587 * g + 0.114 * b < (double)s.shadowLuma) dark += a;
        }
        shadow = wsum > 0 && dark * 100.0 >= wsum * s.shadowRatioPct;
    }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;   // 上から下へ
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP out = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!out) return nullptr;
    BYTE* o = (BYTE*)bits;
    if (!anyAlpha) {
        memcpy(o, in, n * 4);
        return out;
    }
    BYTE curve[256];
    if (shadow) {
        const double power=s.shadowPower10 / 10.0;
        for (int a=0; a<250; ++a) curve[a]=(BYTE)lround(pow(a / 255.0,power)*255.0);
    }
    const BYTE* p=in;
    BYTE* q=o;
    for (size_t i=0; i<n; ++i,p+=4,q+=4) {
        const int a=p[3];
        if (a==255) { memcpy(q,p,4); continue; }
        const int da=a>=250 ? 255 : shadow ? curve[a] : a;
        if (!da) { memset(q,0,4); continue; }
        int b = p[0], g = p[1], r = p[2];
        if (premultiplied) Unpremultiply(b, g, r, a);   // いったん元の色に戻す
        q[0] = (BYTE)(b * da / 255);
        q[1] = (BYTE)(g * da / 255);
        q[2] = (BYTE)(r * da / 255);
        q[3] = (BYTE)da;
    }
    return out;
}

// メディア プレーヤーの更新で「開く」の引き継ぎが元に戻っていたら、MovPlay.exe に直させる。
// 常駐の代わりに、エクスプローラーが動画を表示したとき（この DLL が読まれた窓ごとに 1 回だけ）確かめる。
static LONG g_redirectChecked = 0;
static void CheckRedirect() {
    if (InterlockedExchange(&g_redirectChecked, 1)) return;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MovPlay", 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    const DWORD on = ReadDword(k, L"RedirectOpen", 0);
    const std::wstring exe = ReadString(k, L"Exe");
    RegCloseKey(k);
    if (!on || exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    bool broken = false, found = false;
    HKEY r;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\MovPlay\\Redirect", 0, KEY_READ, &r) == ERROR_SUCCESS) {
        wchar_t name[256];
        for (DWORD i = 0, n = 256; RegEnumKeyExW(r, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; i++, n = 256) {
            HKEY v;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, (std::wstring(L"Software\\Classes\\") + name + L"\\Shell\\open").c_str(), 0, KEY_READ, &v) == ERROR_SUCCESS) {
                found = true;
                if (!ReadString(v, L"ActivatableClassId").empty()) broken = true;   // 純正の値が戻っている
                RegCloseKey(v);
            }
        }
        RegCloseKey(r);
    }
    if (found && !broken) return;
    std::wstring cmd = L"\"" + exe + L"\" --repair";
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static HRESULT MakeThumbnail(IStream* stream, UINT cx, HBITMAP* phbmp, bool* hasAlpha) {
    CheckRedirect();
    const Settings s = LoadSettings();
    if (!EnsureAV(s)) { Log(L"FFmpeg を読めない dir=%s", g_avDir.c_str()); return E_FAIL; }
    Media media;
    if (!media.Open(stream, 8000)) { Log(L"動画を開けない"); return E_FAIL; }
    Log(L"開いた %dx%d %S %S dur=%.3f", media.probe.w, media.probe.h, media.probe.format.c_str(), media.probe.codec.c_str(), media.probe.duration);
    const Probe& p = media.probe;

    // 表示サイズ（画素の縦横比・回転を反映）を cx の枠に収める
    double dw = p.w * p.sar, dh = p.h;
    if (std::abs(p.rotate) % 180 == 90) std::swap(dw, dh);
    const double k = min(1.0, min((double)cx / dw, (double)cx / dh));
    const int tw = max(1, (int)lround(dw * k)), th = max(1, (int)lround(dh * k));
    const size_t need = (size_t)tw * th * 4;

    // 透過素材は位置によって中身が少ないことがあるので、何か所か見て一番中身が多いコマを使う。
    // 先頭（0%）は、ほかで取れなかったときだけ。長さが分からなければ先頭だけ
    const int offsets[4] = { (int)s.offsetPct, (int)s.offsetPct - 20, (int)s.offsetPct + 20, 0 };
    std::vector<BYTE> best;
    double bestScore = -1;
    for (int oi = 0; oi < 4; oi++) {
        const int pct = offsets[oi];
        if (pct < 0 || pct > 95 || (oi == 1 || oi == 2) && p.duration <= 0) continue;
        if (oi == 3 && !best.empty()) break;
        wchar_t ss[64];
        swprintf_s(ss, L"%.3f", p.duration > 0 ? p.duration * pct / 100.0 : 0.0);
        std::vector<BYTE> img;
        if (!media.Grab(ss, tw, th, s.timeoutMs, img) || img.size() < need) continue;
        // 中身の量 = 不透明度の合計。全部不透明なら透過のない動画なので、その 1 枚で決まり
        double score = 0;
        bool opaque = true;
        for (size_t i = 3; i < need; i += 4) { score += img[i]; opaque = opaque && img[i] == 255; }
        if (opaque) { best.swap(img); break; }
        if (score > bestScore) { bestScore = score; best.swap(img); }
        // 画面の 2% 以上に中身があれば十分。ほかの位置は見ない
        if (bestScore >= 255.0 * (double)tw * th * 0.02) break;
    }
    if (best.size() < need) { Log(L"コマを取り出せない"); return E_FAIL; }
    HBITMAP bmp = MakeBitmap(best.data(), tw, th, s, hasAlpha);
    if (!bmp) return E_OUTOFMEMORY;
    *phbmp = bmp;
    return S_OK;
}

// Windows はデータの流れ（Stream）を優先して渡す。パスで渡されたとき（同じプロセス内で使う場合）はファイルを開いて同じ処理にする
class ThumbProvider : public IInitializeWithStream, public IInitializeWithFile, public IThumbnailProvider {
    LONG m_ref = 1;
    IStream* m_stream = nullptr;
public:
    ThumbProvider() { InterlockedIncrement(&g_refModule); }
    ~ThumbProvider() { if (m_stream) m_stream->Release(); InterlockedDecrement(&g_refModule); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        wchar_t iid[64] = {}; StringFromGUID2(riid, iid, 64); Log(L"QueryInterface %s", iid);
        if (riid == IID_IUnknown || riid == IID_IInitializeWithStream) *ppv = static_cast<IInitializeWithStream*>(this);
        else if (riid == IID_IInitializeWithFile) *ppv = static_cast<IInitializeWithFile*>(this);
        else if (riid == IID_IThumbnailProvider) *ppv = static_cast<IThumbnailProvider*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&m_ref); }
    IFACEMETHODIMP_(ULONG) Release() { LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return r; }

    IFACEMETHODIMP Initialize(IStream* stream, DWORD mode) {
        STATSTG st = {}; const bool named = stream && SUCCEEDED(stream->Stat(&st, STATFLAG_DEFAULT));
        Log(L"Initialize(Stream) mode=0x%lx name=%s size=%llu", mode, named && st.pwcsName ? st.pwcsName : L"?", named ? st.cbSize.QuadPart : 0ULL);
        if (named && st.pwcsName) CoTaskMemFree(st.pwcsName);
        if (!stream) return E_INVALIDARG;
        if (m_stream) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        m_stream = stream;
        m_stream->AddRef();
        return S_OK;
    }
    IFACEMETHODIMP Initialize(LPCWSTR path, DWORD) {
        Log(L"Initialize(File) %s", path ? path : L"(null)");
        if (!path) return E_INVALIDARG;
        if (m_stream) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        return SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &m_stream);
    }
    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* alpha) {
        if (!m_stream) return E_UNEXPECTED;
        if (!phbmp || !alpha) return E_POINTER;
        bool hasAlpha = false;
        const ULONGLONG t0 = GetTickCount64();
        const HRESULT hr = MakeThumbnail(m_stream, cx ? cx : 256, phbmp, &hasAlpha);
        Log(L"GetThumbnail cx=%u hr=0x%08lx alpha=%d %llums", cx, (unsigned long)hr, (int)hasAlpha, GetTickCount64() - t0);
        if (SUCCEEDED(hr)) *alpha = hasAlpha ? WTSAT_ARGB : WTSAT_RGB;
        return hr;
    }
};

class Factory : public IClassFactory {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return 2; }
    IFACEMETHODIMP_(ULONG) Release() { return 1; }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) {
        if (outer) return CLASS_E_NOAGGREGATION;
        Log(L"CreateInstance");
        ThumbProvider* p = new (std::nothrow) ThumbProvider();
        if (!p) return E_OUTOFMEMORY;
        const HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL lock) { if (lock) InterlockedIncrement(&g_refModule); else InterlockedDecrement(&g_refModule); return S_OK; }
};
static Factory g_factory;

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    Log(L"DllGetClassObject");
    return clsid == CLSID_MovPlayThumb ? g_factory.QueryInterface(riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}
// FFmpeg を読み込んだあとは DLL を外さない（FFmpeg の内部スレッドが残っていても安全にするため）
STDAPI DllCanUnloadNow() { return g_refModule == 0 && !g_av.ok ? S_OK : S_FALSE; }
BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
#ifdef MOVPLAY_ATTACH_PROBE
        wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        char line[600]; sprintf_s(line, "attach pid=%lu %S\r\n", GetCurrentProcessId(), exe);
        HANDLE f = CreateFileW(L"C:\\Users\\Public\\movplay_probe.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, line, (DWORD)strlen(line), &w, nullptr); CloseHandle(f); }
#endif
    }
    return TRUE;
}
