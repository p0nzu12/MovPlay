// Inproc.h - 透過動画（10 ビットの平面の透過。ProRes 4444 など）の合成を MovPlay の中で行う。
// 式と検証は mov-player/合成の高速化の計算式.md。結果は今の ffmpeg コマンド（overlay と format=yuv420p）と全画素同じ。
//   復号 → 前景（溶かし込み or ffmpeg のフィルター）→ 差分合成（16 画素の区画の印）→ 4:2:0（ffmpeg のフィルター）→ 生の 4:2:0 を書く
// 圧縮と MPEG-TS へのまとめは、今と同じ ffmpeg コマンドが標準入力から受け取って行う。
// NVIDIA のときは圧縮と MPEG-TS も中で行う（Enc。ffmpeg コマンドと同じ設定で、出力は全バイト同じ）。GPU の準備を復号と同時に進められる。
#pragma once
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/opt.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
#include <immintrin.h>
#include <functional>
#include <map>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <thread>

namespace inproc {

#define INPROC_FUNCS(X) \
    X(avformat_open_input) X(avformat_find_stream_info) X(avformat_close_input) X(avformat_seek_file) X(av_read_frame) \
    X(avcodec_find_decoder) X(avcodec_descriptor_get) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) X(avcodec_open2) \
    X(avcodec_send_packet) X(avcodec_receive_frame) X(avcodec_free_context) \
    X(av_packet_alloc) X(av_packet_free) X(av_packet_unref) \
    X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_frame_clone) X(av_frame_get_buffer) X(av_frame_copy_props) \
    X(av_frame_is_writable) X(av_frame_make_writable) \
    X(av_log_set_level) X(av_opt_set) X(av_dict_set) X(av_dict_free) X(av_compare_ts) X(av_strdup) X(av_freep) \
    X(avfilter_graph_alloc) X(avfilter_graph_free) X(avfilter_get_by_name) X(avfilter_graph_alloc_filter) X(avfilter_init_dict) \
    X(avfilter_graph_create_filter) X(avfilter_graph_parse_ptr) X(avfilter_inout_alloc) X(avfilter_inout_free) X(avfilter_graph_config) \
    X(av_buffersrc_parameters_alloc) X(av_buffersrc_parameters_set) X(av_buffersrc_add_frame_flags) X(av_buffersink_get_frame) \
    X(av_buffersink_get_time_base) \
    X(avcodec_find_encoder_by_name) X(avcodec_send_frame) X(avcodec_receive_packet) X(av_packet_rescale_ts) \
    X(avformat_alloc_output_context2) X(avformat_new_stream) X(avcodec_parameters_from_context) X(avio_alloc_context) X(avio_context_free) \
    X(avformat_write_header) X(av_interleaved_write_frame) X(av_write_trailer) X(avformat_free_context) \
    X(av_hwdevice_ctx_create) X(av_buffer_ref) X(av_buffer_unref) X(av_buffer_alloc) X(av_malloc) X(av_color_primaries_from_name) X(av_color_transfer_from_name)

struct AV {
#define X(name) decltype(&::name) name = nullptr;
    INPROC_FUNCS(X)
#undef X
    bool ok = false;
};
inline AV& Av() { static AV a; return a; }

// 同梱の FFmpeg（ffmpeg.exe と同じフォルダー）の DLL を 1 回だけ読む
inline bool Load(const std::wstring& dir) {
    static std::once_flag once;
    std::call_once(once, [&] {
        const wchar_t* names[] = { L"avutil-60.dll", L"avcodec-62.dll", L"avformat-62.dll", L"avfilter-11.dll" };
        HMODULE m[4] = {};
        for (int i = 0; i < 4; i++) if (!(m[i] = LoadLibraryExW((dir + names[i]).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))) return;
        auto find = [&](const char* n) -> FARPROC { for (auto h : m) if (FARPROC f = GetProcAddress(h, n)) return f; return nullptr; };
        AV& a = Av();
        bool all = true;
#define X(name) if (all && !(a.name = (decltype(&::name))find(#name))) all = false;
        INPROC_FUNCS(X)
#undef X
        if (all) { a.av_log_set_level(AV_LOG_QUIET); a.ok = true; }
    });
    return Av().ok;
}

// ===== 合成の部品 =====
// 1023 での割り算 = 掛け算とずらし: floor(x / 1023) = (x * 1025 + 1025) >> 20（0 <= x <= 1023*1023 の全部で確かめてから使う）
inline bool Avx2() {
    static const bool ok = [] {
        if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) return false;
        for (int x = 0; x <= 1023 * 1023; x++) if (((x * 1025 + 1025) >> 20) != x / 1023) return false;
        return true;
    }();
    return ok;
}
inline uint16_t Blend(int d, int s, int a) { return (uint16_t)((d * (1023 - a) + s * a) / 1023); }   // ffmpeg の blend_plane（10 ビット・ストレート）

// 行 y0..y1 を合成して o に書く。fuse なら src は 12 ビットの元のコマ（色 = min((v+2)>>2,1023)、不透明度 = v>>2）、そうでなければ 10 ビットの前景。
// 印 mask（1 区画 1 バイト。下位 4 ビット = 今、上位 4 ビット = 前のコマ。0 透明 1 不透明 2 半透明）
inline void Rows(const AVFrame* src, bool fuse, const AVFrame* bg, AVFrame* o, uint8_t* mask, int bpr, int y0, int y1) {
    const int w = o->width;
    const bool simd = Avx2();
    for (int y = y0; y < y1; y++) {
        const uint16_t* ar = (const uint16_t*)(src->data[3] + (size_t)y * src->linesize[3]);
        uint8_t* m = mask + (size_t)y * bpr;
        const int sh = fuse ? 2 : 0;
        for (int b = 0; b < bpr; b++) {
            const int x = b * 16;
            uint8_t cur = 2;
            if (x + 16 <= w) {
                if (simd) {
                    const __m256i va = _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(ar + x)), sh);
                    cur = _mm256_movemask_epi8(_mm256_cmpeq_epi16(va, _mm256_set1_epi16(1023))) == -1 ? 1 : _mm256_testz_si256(va, va) ? 0 : 2;
                } else {
                    unsigned o1 = 0, a1 = 0xFFFF;
                    for (int k = 0; k < 16; k++) { const unsigned v = ar[x + k] >> sh; o1 |= v; a1 &= v; }
                    cur = a1 == 1023 ? 1 : o1 == 0 ? 0 : 2;
                }
            }
            m[b] = (uint8_t)((m[b] << 4) | cur);
        }
        for (int p = 0; p < 3; p++) {
            const uint16_t* s = (const uint16_t*)(src->data[p] + (size_t)y * src->linesize[p]);
            const uint16_t* d = (const uint16_t*)(bg->data[p] + (size_t)y * bg->linesize[p]);
            uint16_t* q = (uint16_t*)(o->data[p] + (size_t)y * o->linesize[p]);
            for (int b = 0; b < bpr; b++) {
                const int x = b * 16, cur = m[b] & 15, prev = m[b] >> 4;
                if (cur == 0) { if (prev != 0) memcpy(q + x, d + x, 32); continue; }   // 透明: 前も透明なら背景のまま
                if (x + 16 <= w && simd) {
                    __m256i vs = _mm256_loadu_si256((const __m256i*)(s + x));
                    if (fuse) vs = _mm256_min_epu16(_mm256_srli_epi16(_mm256_add_epi16(vs, _mm256_set1_epi16(2)), 2), _mm256_set1_epi16(1023));
                    if (cur == 1) { _mm256_storeu_si256((__m256i*)(q + x), vs); continue; }
                    const __m256i va = _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(ar + x)), sh), vd = _mm256_loadu_si256((const __m256i*)(d + x));
                    const __m256i ia = _mm256_sub_epi16(_mm256_set1_epi16(1023), va), mul = _mm256_set1_epi32(1025);
                    // (d, s) と (1023-a, a) を交互に並べ、madd で d*(1023-a) + s*a を 32 ビットで一度に
                    const __m256i lo = _mm256_madd_epi16(_mm256_unpacklo_epi16(vd, vs), _mm256_unpacklo_epi16(ia, va));
                    const __m256i hi = _mm256_madd_epi16(_mm256_unpackhi_epi16(vd, vs), _mm256_unpackhi_epi16(ia, va));
                    _mm256_storeu_si256((__m256i*)(q + x), _mm256_packus_epi32(
                        _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(lo, mul), mul), 20),
                        _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(hi, mul), mul), 20)));
                    continue;
                }
                const int end = (std::min)(x + 16, w);
                for (int k = x; k < end; k++) {
                    const int sv = fuse ? (std::min)((s[k] + 2) >> 2, 1023) : s[k];
                    const int av = ar[k] >> sh;
                    q[k] = cur == 1 ? (uint16_t)sv : Blend(d[k], sv, av);
                }
            }
        }
    }
}
// 溶かし込みの式が、ffmpeg の前景の変換（最初のコマ）と全画素同じか
inline bool FuseMatches(const AVFrame* src, const AVFrame* fg) {
    if (src->format != AV_PIX_FMT_YUVA444P12LE || fg->format != AV_PIX_FMT_YUVA444P10LE || src->width != fg->width || src->height != fg->height) return false;
    for (int p = 0; p < 4; p++) for (int y = 0; y < src->height; y++) {
        const uint16_t* a = (const uint16_t*)(src->data[p] + (size_t)y * src->linesize[p]);
        const uint16_t* b = (const uint16_t*)(fg->data[p] + (size_t)y * fg->linesize[p]);
        for (int x = 0; x < src->width; x++) if ((p == 3 ? a[x] >> 2 : (std::min)((a[x] + 2) >> 2, 1023)) != b[x]) return false;
    }
    return true;
}

// ===== フィルターのグラフ（ffmpeg コマンドと同じ既定: 自動で挟む変換は bicubic） =====
struct Graph {
    AVFilterGraph* g = nullptr; AVFilterContext* src = nullptr; AVFilterContext* sink = nullptr;
    ~Graph() { if (g) Av().avfilter_graph_free(&g); }
    // desc の入力は [in]、出力は [out]。proto が無ければ入力なし
    bool Make(const std::string& desc, const AVFrame* proto, AVRational tb, int threads) {
        AV& a = Av();
        g = a.avfilter_graph_alloc();
        if (!g) return false;
        a.av_opt_set(g, "scale_sws_opts", "flags=bicubic", 0);
        if (threads > 0) g->nb_threads = threads;
        if (a.avfilter_graph_create_filter(&sink, a.avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, g) < 0) return false;
        AVFilterInOut* ins = a.avfilter_inout_alloc(); AVFilterInOut* outs = nullptr;
        if (!ins) return false;
        ins->name = a.av_strdup("out"); ins->filter_ctx = sink; ins->pad_idx = 0; ins->next = nullptr;
        if (proto) {
            src = a.avfilter_graph_alloc_filter(g, a.avfilter_get_by_name("buffer"), "in");
            AVBufferSrcParameters* par = a.av_buffersrc_parameters_alloc();
            if (!src || !par) { a.avfilter_inout_free(&ins); a.av_freep(&par); return false; }
            par->format = proto->format; par->time_base = tb; par->width = proto->width; par->height = proto->height;
            par->sample_aspect_ratio = proto->sample_aspect_ratio.den > 0 ? proto->sample_aspect_ratio : AVRational{ 0, 1 };
            par->color_space = proto->colorspace; par->color_range = proto->color_range; par->alpha_mode = proto->alpha_mode;
            const int r = a.av_buffersrc_parameters_set(src, par);
            a.av_freep(&par);
            if (r < 0 || a.avfilter_init_dict(src, nullptr) < 0) { a.avfilter_inout_free(&ins); return false; }
            outs = a.avfilter_inout_alloc();
            if (!outs) { a.avfilter_inout_free(&ins); return false; }
            outs->name = a.av_strdup("in"); outs->filter_ctx = src; outs->pad_idx = 0; outs->next = nullptr;
        }
        const int r = a.avfilter_graph_parse_ptr(g, desc.c_str(), &ins, &outs, nullptr);
        a.avfilter_inout_free(&ins); a.avfilter_inout_free(&outs);
        return r >= 0 && a.avfilter_graph_config(g, nullptr) >= 0;
    }
    bool Push(AVFrame* f, int flags = AV_BUFFERSRC_FLAG_KEEP_REF) { return Av().av_buffersrc_add_frame_flags(src, f, flags) >= 0; }
    AVFrame* Pull() { AVFrame* f = Av().av_frame_alloc(); if (f && Av().av_buffersink_get_frame(sink, f) >= 0) return f; Av().av_frame_free(&f); return nullptr; }
};

// MovPlay の中で覚えておくもの（背景のコマと、溶かし込みが使えるかの確認結果）
struct MemoStore { std::mutex m; std::map<std::string, AVFrame*> bg; std::map<std::string, bool> fuse; };
inline MemoStore& Memo() { static MemoStore x; return x; }

struct Job {
    std::string src;                  // 動画（UTF-8）
    std::string bg, fg, tail;         // 背景・前景・4:2:0 のフィルターの文字列（Prepare と同じ）
    int tw = 0, th = 0;
    double ss = 0; bool seek = false; // 区間の頭から（seek なら ffmpeg の -ss と同じ正確なシーク）
    int threads = 0;                  // 0 = 自動。4 論理 CPU 以下ならその数（ffmpeg の -threads と同じ）
    bool bare = false;                // 試験用: Matroska で包まず生の 4:2:0 だけを書く
    bool noTable = false;             // 試験用: 置換表を使わない
    std::function<bool(AVBufferRef*)> sink;   // あれば、詰めた 4:2:0 を 1 コマずつここへ渡す（参照を 1 つ渡す。写し取らない。Matroska で包まない）
};
struct Stats { int frames = 0, reused = 0; bool fused = false; std::string why; double tLoad = 0, tOpen = 0, tFirst = 0, t30 = 0, tDec = 0, tFg = 0, tBg = 0, tFuse = 0, tComp = 0; };   // t* = 始めてからのミリ秒（試験の記録用）
inline double NowMs() { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1000.0 / f.QuadPart; }   // why = 失敗した場所（試験の記録用）

// 生の 4:2:0（Y・U・V の順、行の詰め物なし）を out に書き続ける。
// 戻り値: 0 = 最後まで書いた、1 = 1 コマも書く前に失敗（今の方式へ戻す）、2 = 止められた・書けなくなった
inline int Produce(const std::wstring& dir, const Job& jb, HANDLE out, const std::function<bool()>& cancelled, Stats& stat) {
    const double t0 = NowMs();
    if (!Load(dir)) return 1;
    stat.tLoad = NowMs() - t0;
    AV& a = Av();
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVPacket* pkt = a.av_packet_alloc();
    AVFrame* fr = a.av_frame_alloc();
    AVFrame *bg = nullptr, *o = nullptr, *tags = nullptr;
    Graph gf, gt;
    std::vector<uint8_t> mask;
    AVBufferRef* last = nullptr;   // 最後に詰めた 4:2:0（置換表へは参照を足すだけで入れる）
    std::string bgKey, fuseKey;   // 覚えておく背景・溶かし込みの確認結果の見出し
    int result = 1, vi = -1, bpr = 0;
    bool fuse = false, intra = false, started = false;
    AVRational tb{ 1, 1 }, fgTb{ 1, 1 };
    // 置換表（囲碁の同一局面の表と同じ考え）: 1 コマずつ独立に圧縮された形式で、圧縮データが全バイト同じなら絵も同じ
    struct Entry { std::vector<uint8_t> pkt; AVBufferRef* raw = nullptr; unsigned long long used = 0; };
    std::vector<Entry> table;
    unsigned long long tick = 0;
    const size_t tableMax = 16;
    // 共有スレッドプールで 16 行ずつ取り合う（呼び出し元も手伝う）
    struct Work { const AVFrame* src; bool fuse; const AVFrame* bg; AVFrame* o; uint8_t* mask; int bpr; std::atomic<int> next; } wk;
    PTP_WORK tp = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* c, PTP_WORK) {
        Work& w = *(Work*)c;
        for (int y; (y = w.next.fetch_add(16)) < w.o->height;) Rows(w.src, w.fuse, w.bg, w.o, w.mask, w.bpr, y, (std::min)(y + 16, w.o->height));
    }, &wk, nullptr);
    const int workers = (int)(std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));

    auto writeRaw = [&](const uint8_t* p, size_t n) {
        while (n) { DWORD w = 0; if (!WriteFile(out, p, (DWORD)(std::min)(n, (size_t)1 << 24), &w, nullptr) || !w) return false; p += w; n -= w; }
        return true;
    };
    // 受け渡しは Matroska（長さ不明の生配信の形）で包む。配布用 ffmpeg に入っている読み込み部品だけで受け取れる。
    // 中身は生の 4:2:0（I420）。時刻は ffmpeg 側の -r で一定の間隔にするので、ここでは 1 コマ 1 ミリ秒ずつ進めるだけ
    bool headerSent = false;
    unsigned long long clusterNo = 0;
    auto elem = [](std::string& b, uint32_t id, const std::string& body) {
        if (id > 0xFFFFFF) b += (char)(id >> 24);
        if (id > 0xFFFF) b += (char)(id >> 16);
        if (id > 0xFF) b += (char)(id >> 8);
        b += (char)id;
        // 大きさは 8 バイトの形（0x01 + 7 バイト）でそろえる
        const unsigned long long n = body.size();
        b += (char)0x01; for (int s = 48; s >= 0; s -= 8) b += (char)(n >> s);
        b += body;
    };
    auto uint = [](unsigned long long v) { std::string r; int n = 1; while (n < 8 && (v >> (8 * n))) n++; for (int s = (n - 1) * 8; s >= 0; s -= 8) r += (char)(v >> s); return r; };
    const AVFrame* colorFrom = nullptr;   // 色の種類は最初の 4:2:0 のコマ（setparams の後）から写す
    auto sendHeader = [&]() {
        std::string ebml, info, video, track, tracks, out, colour;
        elem(ebml, 0x4286, uint(1)); elem(ebml, 0x42F7, uint(1)); elem(ebml, 0x42F2, uint(4)); elem(ebml, 0x42F3, uint(8));
        elem(ebml, 0x4282, "matroska"); elem(ebml, 0x4287, uint(4)); elem(ebml, 0x4285, uint(2));
        elem(out, 0x1A45DFA3, ebml);
        out += "\x18\x53\x80\x67"; out += "\x01\xFF\xFF\xFF\xFF\xFF\xFF\xFF";   // Segment（長さ不明）
        elem(info, 0x2AD7B1, uint(1000000)); elem(info, 0x4D80, "MovPlay"); elem(info, 0x5741, "MovPlay");
        elem(out, 0x1549A966, info);
        elem(video, 0xB0, uint(jb.tw)); elem(video, 0xBA, uint(jb.th)); elem(video, 0x2EB524, "I420");
        if (colorFrom) {
            // Colour: 行列・範囲（1 = テレビの範囲 16-235、2 = 全範囲）・明るさの曲線・原色。番号は ffmpeg と同じ ISO/IEC 23091-4
            elem(colour, 0x55B1, uint(colorFrom->colorspace));
            elem(colour, 0x55B9, uint(colorFrom->color_range == AVCOL_RANGE_JPEG ? 2 : colorFrom->color_range == AVCOL_RANGE_MPEG ? 1 : 0));
            elem(colour, 0x55BA, uint(colorFrom->color_trc));
            elem(colour, 0x55BB, uint(colorFrom->color_primaries));
            elem(video, 0x55B0, colour);
        }
        elem(track, 0xD7, uint(1)); elem(track, 0x73C5, uint(1)); elem(track, 0x83, uint(1)); elem(track, 0x86, "V_UNCOMPRESSED");
        elem(track, 0x9C, uint(0)); elem(track, 0xE0, video);
        elem(tracks, 0xAE, track);
        elem(out, 0x1654AE6B, tracks);
        return writeRaw((const uint8_t*)out.data(), out.size());
    };
    // 1 コマ = Cluster（長さ不明）+ 時刻 + SimpleBlock（中身）
    auto sendFrame = [&](AVBufferRef* b) {
        if (jb.sink) return jb.sink(a.av_buffer_ref(b));
        const uint8_t* p = b->data;
        const size_t n = b->size;
        if (jb.bare) return writeRaw(p, n);
        if (!headerSent) { if (!sendHeader()) return false; headerSent = true; }
        std::string h = "\x1F\x43\xB6\x75"; h += "\x01\xFF\xFF\xFF\xFF\xFF\xFF\xFF";
        { std::string t; elem(t, 0xE7, uint(clusterNo++)); h += t; }
        h += (char)0xA3;
        const unsigned long long sz = n + 4;
        h += (char)0x01; for (int s = 48; s >= 0; s -= 8) h += (char)(sz >> s);
        h += (char)0x81; h += (char)0; h += (char)0; h += (char)0x80;   // トラック 1、相対時刻 0、キーフレーム
        return writeRaw((const uint8_t*)h.data(), h.size()) && writeRaw(p, n);
    };
    // 4:2:0 のコマを詰めて書く
    auto emit = [&](const AVFrame* f) {
        if (!colorFrom) colorFrom = f;
        const int w = f->width, h = f->height;
        AVBufferRef* b = a.av_buffer_alloc((size_t)w * h + 2 * (size_t)((w + 1) / 2) * ((h + 1) / 2));
        if (!b) return false;
        uint8_t* q = b->data;
        for (int p = 0; p < 3; p++) {
            const int pw = p ? (w + 1) / 2 : w, ph = p ? (h + 1) / 2 : h;
            for (int y = 0; y < ph; y++, q += pw) memcpy(q, f->data[p] + (size_t)y * f->linesize[p], pw);
        }
        const bool ok = sendFrame(b);
        a.av_buffer_unref(&last);
        last = b;
        if (!stat.frames) stat.tFirst = NowMs() - t0;
        colorFrom = nullptr;   // f はこのあと手放される（見出しは最初の 1 回だけ）
        return ok;
    };
    // 1 コマを合成して 4:2:0 にして書く。戻り値 false = 書けない・失敗
    auto handle = [&](AVFrame* f) -> bool {
        AVFrame* src = nullptr;
        if (!stat.tDec) stat.tDec = NowMs() - t0;
        if (!gf.g) {
            // 最初のコマ: 前景のフィルターを ffmpeg と同じ条件で作る
            if (!gf.Make(jb.fg, f, tb, jb.threads)) { stat.why = "fg graph"; return false; }
            fgTb = a.av_buffersink_get_time_base(gf.sink);
        }
        if (!stat.tFg) stat.tFg = NowMs() - t0;
        if (fuse) {
            src = a.av_frame_clone(f);
        } else {
            if (!gf.Push(f)) return false;
            src = gf.Pull();
            if (!src) return true;   // まだ出ない（次のコマで）
        }
        if (!bg) {
            // 背景: 今と同じ合成に「全部透明な前景」を 1 枚通して作る（a=0 なら出力は背景そのもの）
            if (src->format != AV_PIX_FMT_YUVA444P10LE || src->width != jb.tw || src->height != jb.th) { a.av_frame_free(&src); return false; }
            // 同じ条件の背景と溶かし込みの確認結果は、MovPlay の中で覚えておく（シークで作り直すたびに 50〜60 ms かかっていた）
            bgKey = jb.bg + "|" + std::to_string(src->width) + "x" + std::to_string(src->height) + "|" + std::to_string(src->colorspace) + "," +
                std::to_string(src->color_range) + "," + std::to_string(src->color_primaries) + "," + std::to_string(src->color_trc) + "," + std::to_string(src->alpha_mode) + "," +
                std::to_string(src->sample_aspect_ratio.num) + "/" + std::to_string(src->sample_aspect_ratio.den);
            fuseKey = jb.src + "|" + jb.fg + "|" + bgKey;
            {
                std::lock_guard<std::mutex> lk(Memo().m);
                auto b = Memo().bg.find(bgKey);
                auto u = Memo().fuse.find(fuseKey);
                if (b != Memo().bg.end() && u != Memo().fuse.end()) { bg = a.av_frame_clone(b->second); fuse = u->second; }
            }
            if (bg) { stat.fused = fuse; stat.tBg = stat.tFuse = NowMs() - t0; tags = a.av_frame_clone(src); }
        }
        if (!bg) {
            Graph gb;
            AVFrame* clear = a.av_frame_clone(src);
            bool okb = clear && a.av_frame_make_writable(clear) >= 0 &&
                gb.Make(jb.bg + ",loop=loop=-1:size=1,setpts=N[bg];[in]null[fg];[bg][fg]overlay=shortest=1:alpha=straight:format=yuv444p10[out]", clear, fgTb, jb.threads);
            if (okb) {
                for (int y = 0; y < clear->height; y++) memset(clear->data[3] + (size_t)y * clear->linesize[3], 0, (size_t)clear->width * 2);
                okb = gb.Push(clear, 0); clear = nullptr;
                gb.Push(nullptr, 0);
                bg = gb.Pull();
            }
            a.av_frame_free(&clear);
            if (!okb || !bg || bg->format != AV_PIX_FMT_YUV444P10LE) { stat.why = "bg"; a.av_frame_free(&src); return false; }
            stat.tBg = NowMs() - t0;
            // 溶かし込みが使えるか（最初のコマの全画素で確かめる）
            fuse = FuseMatches(f, src);
            stat.tFuse = NowMs() - t0;
            stat.fused = fuse;
            tags = a.av_frame_clone(src);
            {
                std::lock_guard<std::mutex> lk(Memo().m);
                Memo().fuse[fuseKey] = fuse;
                auto& slot = Memo().bg[bgKey];
                if (!slot) slot = a.av_frame_clone(bg);
            }
        }
        if (!o || !a.av_frame_is_writable(o)) {
            // 背景で埋めた出力を使い回す（後段が手放していなければ作り直し、印も全部「透明」に）
            a.av_frame_free(&o);
            o = a.av_frame_alloc();
            if (!o) { a.av_frame_free(&src); return false; }
            o->format = AV_PIX_FMT_YUV444P10LE; o->width = bg->width; o->height = bg->height;
            if (a.av_frame_get_buffer(o, 0) < 0) { a.av_frame_free(&src); return false; }
            for (int p = 0; p < 3; p++) for (int y = 0; y < o->height; y++)
                memcpy(o->data[p] + (size_t)y * o->linesize[p], bg->data[p] + (size_t)y * bg->linesize[p], (size_t)o->width * 2);
            bpr = (o->width + 15) / 16;
            mask.assign((size_t)bpr * o->height, 0);
        }
        const bool srcIsRaw = src->format == AV_PIX_FMT_YUVA444P12LE;
        a.av_frame_copy_props(o, srcIsRaw ? tags : src);
        o->pts = src->pts; o->duration = src->duration;
        wk.src = src; wk.fuse = srcIsRaw; wk.bg = bg; wk.o = o; wk.mask = mask.data(); wk.bpr = bpr; wk.next = 0;
        for (int i = 1; i < workers; i++) SubmitThreadpoolWork(tp);
        for (int y; (y = wk.next.fetch_add(16)) < o->height;) Rows(src, srcIsRaw, bg, o, mask.data(), bpr, y, (std::min)(y + 16, o->height));
        WaitForThreadpoolWorkCallbacks(tp, FALSE);
        a.av_frame_free(&src);
        if (!stat.tComp) stat.tComp = NowMs() - t0;
        if (!gt.g && !gt.Make(jb.tail, o, fgTb, jb.threads)) { stat.why = "tail graph"; return false; }
        if (!gt.Push(o)) { stat.why = "tail push"; return false; }
        while (AVFrame* r = gt.Pull()) {
            const bool ok = emit(r);
            a.av_frame_free(&r);
            if (!ok) { stat.why = "write " + std::to_string(GetLastError()); return false; }
            stat.frames++;
            if (stat.frames == 30) stat.t30 = NowMs() - t0;
            started = true;
        }
        return true;
    };

    do {
        if (!pkt || !fr || !tp) break;
        if (a.avformat_open_input(&fmt, jb.src.c_str(), nullptr, nullptr) < 0) { fmt = nullptr; break; }
        if (a.avformat_find_stream_info(fmt, nullptr) < 0) break;
        for (unsigned i = 0; i < fmt->nb_streams; i++) if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vi = (int)i; break; }
        if (vi < 0) break;
        AVStream* st = fmt->streams[vi];
        tb = st->time_base;
        const AVCodec* codec = a.avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec || !(dec = a.avcodec_alloc_context3(codec)) || a.avcodec_parameters_to_context(dec, st->codecpar) < 0) break;
        dec->pkt_timebase = st->time_base;
        const AVCodecDescriptor* desc = a.avcodec_descriptor_get(st->codecpar->codec_id);
        intra = desc && (desc->props & AV_CODEC_PROP_INTRA_ONLY);
        // 1 コマずつ独立の形式は、コマの中を分けて同時に復号する（遅れが出ないので置換表と順番がずれない。絵は同じ）
        if (intra) dec->thread_type = FF_THREAD_SLICE;
        AVDictionary* opts = nullptr;
        a.av_dict_set(&opts, "threads", jb.threads > 0 ? std::to_string(jb.threads).c_str() : "auto", 0);
        const int r = a.avcodec_open2(dec, codec, &opts);
        a.av_dict_free(&opts);
        if (r < 0) break;
        stat.tOpen = NowMs() - t0;

        // ffmpeg の -ss と同じ: 動画の開始時刻を足し、B フレームのある形式は少し手前から読み、指定より前のコマは使わない
        const AVRational us{ 1, AV_TIME_BASE };
        int64_t target = llround(jb.ss * AV_TIME_BASE);
        if (fmt->start_time != AV_NOPTS_VALUE) target += fmt->start_time;
        if (jb.seek) {
            int64_t ts = target;
            if (!(fmt->iformat->flags & AVFMT_SEEK_TO_PTS))
                for (unsigned i = 0; i < fmt->nb_streams; i++) if (fmt->streams[i]->codecpar->video_delay) { ts -= 3 * AV_TIME_BASE / 23; break; }
            a.avformat_seek_file(fmt, -1, INT64_MIN, ts, ts, 0);
        }
        bool eof = false, fail = false;
        auto drainDecoder = [&]() -> bool {
            for (;;) {
                const int rr = a.avcodec_receive_frame(dec, fr);
                if (rr < 0) return rr == AVERROR(EAGAIN) || rr == AVERROR_EOF;
                fr->pts = fr->best_effort_timestamp;   // ffmpeg コマンドと同じ
                if (jb.seek && fr->pts != AV_NOPTS_VALUE && a.av_compare_ts(fr->pts, tb, target, us) < 0) { a.av_frame_unref(fr); continue; }
                const bool ok = handle(fr);
                a.av_frame_unref(fr);
                if (!ok) return false;
            }
        };
        while (!eof && !fail) {
            if (cancelled()) { result = 2; fail = true; break; }
            if (a.av_read_frame(fmt, pkt) < 0) { eof = true; a.avcodec_send_packet(dec, nullptr); if (!drainDecoder()) fail = true; break; }
            if (pkt->stream_index != vi) { a.av_packet_unref(pkt); continue; }
            // 置換表: 同じ圧縮データを前に処理していれば、その 4:2:0 をそのまま書く（復号も合成も省く）
            if (intra && started && fuse && !jb.noTable) {
                Entry* hit = nullptr;
                for (auto& e : table) if (e.pkt.size() == (size_t)pkt->size && !memcmp(e.pkt.data(), pkt->data, pkt->size)) { hit = &e; break; }
                bool before = false;
                if (hit && jb.seek) {
                    const int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
                    before = pts != AV_NOPTS_VALUE && a.av_compare_ts(pts, tb, target, us) < 0;
                }
                if (hit && !before) {
                    hit->used = ++tick;
                    a.av_packet_unref(pkt);
                    if (!sendFrame(hit->raw)) { result = 2; fail = true; break; }
                    stat.frames++; stat.reused++;
                    if (stat.frames == 30) stat.t30 = NowMs() - t0;
                    continue;
                }
                // 表に入れる（あとで 4:2:0 ができたら中身を入れる）
                const size_t before_frames = (size_t)stat.frames;
                std::vector<uint8_t> key(pkt->data, pkt->data + pkt->size);
                if (a.avcodec_send_packet(dec, pkt) < 0) { a.av_packet_unref(pkt); continue; }
                a.av_packet_unref(pkt);
                if (!drainDecoder()) { fail = true; break; }
                if ((size_t)stat.frames == before_frames + 1) {
                    if (table.size() >= tableMax) {
                        auto old = std::min_element(table.begin(), table.end(), [](const Entry& x, const Entry& y) { return x.used < y.used; });
                        a.av_buffer_unref(&old->raw);
                        table.erase(old);
                    }
                    table.push_back({ std::move(key), a.av_buffer_ref(last), ++tick });
                }
                continue;
            }
            if (a.avcodec_send_packet(dec, pkt) < 0) { a.av_packet_unref(pkt); continue; }
            a.av_packet_unref(pkt);
            if (!drainDecoder()) { fail = true; break; }
        }
        if (fail) { if (result != 2) result = started ? 2 : 1; break; }
        // 終わり: フィルターに残っているコマを出す
        if (!fuse && gf.g) {
            gf.Push(nullptr, 0);
            while (AVFrame* rest = gf.Pull()) {
                // 前景の残りも同じく合成する（溶かし込みでないときだけ）
                AVFrame* keep = rest;
                if (!o) { a.av_frame_free(&keep); continue; }
                a.av_frame_copy_props(o, keep);
                wk.src = keep; wk.fuse = false; wk.bg = bg; wk.o = o; wk.mask = mask.data(); wk.bpr = bpr; wk.next = 0;
                for (int i = 1; i < workers; i++) SubmitThreadpoolWork(tp);
                for (int y; (y = wk.next.fetch_add(16)) < o->height;) Rows(keep, false, bg, o, mask.data(), bpr, y, (std::min)(y + 16, o->height));
                WaitForThreadpoolWorkCallbacks(tp, FALSE);
                a.av_frame_free(&keep);
                if (gt.g) { gt.Push(o); while (AVFrame* r2 = gt.Pull()) { emit(r2); a.av_frame_free(&r2); stat.frames++; } }
            }
        }
        if (gt.g) { gt.Push(nullptr, 0); while (AVFrame* r2 = gt.Pull()) { emit(r2); a.av_frame_free(&r2); stat.frames++; } }
        result = started ? 0 : 1;
    } while (false);

    if (tp) { WaitForThreadpoolWorkCallbacks(tp, TRUE); CloseThreadpoolWork(tp); }
    a.av_frame_free(&o); a.av_frame_free(&bg); a.av_frame_free(&tags); a.av_frame_free(&fr);
    a.av_packet_free(&pkt);
    a.av_buffer_unref(&last);
    for (auto& t : table) a.av_buffer_unref(&t.raw);
    if (dec) a.avcodec_free_context(&dec);
    if (fmt) a.avformat_close_input(&fmt);
    return result;
}

// ===== 圧縮と MPEG-TS（NVIDIA）=====
// ffmpeg コマンド（-init_hw_device cuda -r R -f matroska -i pipe:0 -c:v h264_nvenc ... -force_key_frames K -output_ts_offset S
// -muxdelay 0 -muxpreload 0 -f mpegts -）が中でしていることと同じ設定にする。試作と MovPlay の両方で出力の全バイト一致を確かめた。
// GPU（CUDA）は MovPlay の中で 1 回だけ用意して使い回す（シークで作り直すときも準備し直さない）
inline AVBufferRef* Cuda(const std::wstring& dir) {
    static std::once_flag once;
    static AVBufferRef* dev = nullptr;
    std::call_once(once, [&] { if (Load(dir) && Av().av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_CUDA, "0", nullptr, 0) < 0) dev = nullptr; });
    return dev;
}
struct EncParams {
    int w = 0, h = 0;
    AVRational rate{ 0, 1 };
    std::vector<std::pair<std::string, std::string>> opts;   // エンコーダーの設定（-preset p4 などから - を外したもの。b:v は b）
    std::string prim, trc, title, ss;                        // 原色・明るさの曲線の名前、題名、-output_ts_offset の文字列
    std::vector<int64_t> keys;                               // -force_key_frames の時刻（マイクロ秒、区間の頭から）
};
struct Enc {
    std::function<bool(const uint8_t*, size_t)> out;         // できた MPEG-TS を渡す先
    AVCodecContext* e = nullptr;
    AVFormatContext* oc = nullptr;
    AVStream* st = nullptr;
    AVPacket* pk = nullptr;
    AVFrame* f = nullptr;
    EncParams p;
    int64_t n = 0;
    size_t ki = 0;
    bool muxing = false, failed = false;
    // GPU の準備とエンコーダーを開く（復号と同時に別のスレッドで呼ぶ）
    bool Open(const std::wstring& dir, const EncParams& prm) {
        p = prm;
        AVBufferRef* dev = Cuda(dir);
        AV& a = Av();
        if (!dev) return false;
        const AVCodec* c = a.avcodec_find_encoder_by_name("h264_nvenc");
        const int prim = a.av_color_primaries_from_name(p.prim.c_str()), trc = a.av_color_transfer_from_name(p.trc.c_str());
        if (!c || prim < 0 || trc < 0 || !(e = a.avcodec_alloc_context3(c)) || !(pk = a.av_packet_alloc()) || !(f = a.av_frame_alloc())) return false;
        e->width = p.w; e->height = p.h; e->pix_fmt = AV_PIX_FMT_YUV420P;
        e->time_base = AVRational{ p.rate.den, p.rate.num }; e->framerate = p.rate;   // ffmpeg: フィルターの出力の時間の単位（1/R）
        e->sample_aspect_ratio = AVRational{ 0, 1 };
        e->bits_per_raw_sample = 8;
        e->color_range = AVCOL_RANGE_MPEG; e->colorspace = AVCOL_SPC_BT709;
        e->color_primaries = (AVColorPrimaries)prim; e->color_trc = (AVColorTransferCharacteristic)trc;
        e->chroma_sample_location = AVCHROMA_LOC_UNSPECIFIED;
        e->field_order = AV_FIELD_PROGRESSIVE;
        e->flags |= AV_CODEC_FLAG_COPY_OPAQUE | AV_CODEC_FLAG_FRAME_DURATION;   // ffmpeg コマンドが付ける印
        e->hw_device_ctx = a.av_buffer_ref(dev);
        AVDictionary* d = nullptr;
        for (auto& kv : p.opts) a.av_dict_set(&d, kv.first.c_str(), kv.second.c_str(), 0);
        const int r = a.avcodec_open2(e, c, &d);
        a.av_dict_free(&d);
        return r >= 0;
    }
    static int Write(void* o, const uint8_t* b, int n) {
        Enc& s = *(Enc*)o;
        if (!s.out(b, (size_t)n)) { s.failed = true; return AVERROR(EPIPE); }
        return n;
    }
    bool Drain() {
        AV& a = Av();
        for (;;) {
            const int r = a.avcodec_receive_packet(e, pk);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
            if (r < 0) return false;
            a.av_packet_rescale_ts(pk, e->time_base, st->time_base);
            pk->stream_index = 0;
            if (a.av_interleaved_write_frame(oc, pk) < 0 || failed) return false;
        }
    }
    // 詰めた 4:2:0 を 1 コマ圧縮する（最初のコマで MPEG-TS の見出しを書く）。圧縮のスレッドで呼ぶ
    bool Encode(AVBufferRef* b) {
        AV& a = Av();
        const int cw = (p.w + 1) / 2, ch = (p.h + 1) / 2;
        if ((size_t)b->size != (size_t)p.w * p.h + 2 * (size_t)cw * ch) return false;
        if (!muxing) {
            if (a.avformat_alloc_output_context2(&oc, nullptr, "mpegts", nullptr) < 0) return false;
            oc->max_delay = 0;                                            // -muxdelay 0（-muxpreload 0 は何も設定しない）
            a.av_dict_set(&oc->metadata, "title", p.title.c_str(), 0);
            if (!(st = a.avformat_new_stream(oc, nullptr))) return false;
            st->time_base = e->time_base;
            st->avg_frame_rate = e->framerate;
            st->sample_aspect_ratio = e->sample_aspect_ratio;
            if (a.avcodec_parameters_from_context(st->codecpar, e) < 0) return false;
            uint8_t* buf = (uint8_t*)a.av_malloc(32768);
            if (!buf || !(oc->pb = a.avio_alloc_context(buf, 32768, 1, this, nullptr, Write, nullptr))) return false;
            AVDictionary* d = nullptr;
            a.av_dict_set(&d, "output_ts_offset", p.ss.c_str(), 0);
            const int r = a.avformat_write_header(oc, &d);
            a.av_dict_free(&d);
            if (r < 0 || failed) return false;
            muxing = true;
        }
        f->format = AV_PIX_FMT_YUV420P; f->width = p.w; f->height = p.h;
        f->buf[0] = a.av_buffer_ref(b);   // 参照を渡す（エンコーダーは写し取らずに GPU へ送る）
        if (!f->buf[0]) return false;
        f->data[0] = b->data; f->data[1] = f->data[0] + (size_t)p.w * p.h; f->data[2] = f->data[1] + (size_t)cw * ch;
        f->linesize[0] = p.w; f->linesize[1] = f->linesize[2] = cw;
        f->pts = n; f->duration = 1; f->time_base = e->time_base;
        f->color_range = e->color_range; f->color_primaries = e->color_primaries; f->color_trc = e->color_trc; f->colorspace = e->colorspace;
        f->pict_type = AV_PICTURE_TYPE_NONE;
        // -force_key_frames: その時刻を過ぎた最初のコマを I（-forced-idr 1 で IDR）にする。1 コマで 1 つだけ進む（ffmpeg と同じ）
        if (ki < p.keys.size() && a.av_compare_ts(n, e->time_base, p.keys[ki], AVRational{ 1, AV_TIME_BASE }) >= 0) { f->pict_type = AV_PICTURE_TYPE_I; ki++; }
        n++;
        const int r = a.avcodec_send_frame(e, f);
        a.av_frame_unref(f);
        return r >= 0 && Drain();
    }
    // 復号・合成のスレッドと圧縮のスレッドを分け、間に 4 コマまでの待ち行列を置く（GPU が復号を待たない）
    std::function<bool()> cancelled;
    std::mutex qm;
    std::condition_variable qcv;
    std::deque<AVBufferRef*> q;
    std::thread worker;
    bool done = false;
    std::atomic<bool> bad{ false };
    // 1 コマ渡す（参照を受け取る）。待ち行列が埋まっていたら空くまで待つ
    bool Push(AVBufferRef* b) {
        if (!worker.joinable()) worker = std::thread([this] {
            for (;;) {
                AVBufferRef* x = nullptr;
                {
                    std::unique_lock<std::mutex> lk(qm);
                    qcv.wait(lk, [&] { return done || !q.empty(); });
                    if (q.empty()) return;
                    x = q.front(); q.pop_front();
                }
                qcv.notify_all();
                if (!bad && !Encode(x)) bad = true;
                Av().av_buffer_unref(&x);
                if (bad) qcv.notify_all();
            }
        });
        std::unique_lock<std::mutex> lk(qm);
        while (q.size() >= 4 && !bad) {
            if (cancelled && cancelled()) break;
            qcv.wait_for(lk, std::chrono::milliseconds(20));
        }
        if (bad || q.size() >= 4) { lk.unlock(); Av().av_buffer_unref(&b); return false; }
        q.push_back(b);
        lk.unlock();
        qcv.notify_all();
        return true;
    }
    void Stop() {   // 圧縮のスレッドを終わらせる（残りは捨てる・全部出してから）
        if (!worker.joinable()) return;
        { std::lock_guard<std::mutex> lk(qm); done = true; }
        qcv.notify_all();
        worker.join();
        for (auto* x : q) Av().av_buffer_unref(&x);
        q.clear();
    }
    // 残りを出し切って MPEG-TS を閉じる
    bool Finish() {
        AV& a = Av();
        Stop();   // 待ち行列を全部圧縮してから
        if (bad || !muxing) return false;
        if (a.avcodec_send_frame(e, nullptr) < 0 || !Drain()) return false;
        return a.av_write_trailer(oc) >= 0 && !failed;
    }
    ~Enc() {
        AV& a = Av();
        if (!a.ok) return;
        { std::lock_guard<std::mutex> lk(qm); bad = true; }   // 残りは圧縮しない
        Stop();
        if (oc) {
            if (oc->pb) { a.av_freep(&oc->pb->buffer); a.avio_context_free(&oc->pb); }
            a.avformat_free_context(oc);
        }
        a.av_frame_free(&f);
        a.av_packet_free(&pk);
        if (e) a.avcodec_free_context(&e);
    }
};

}   // namespace inproc
