// MovPlay.exe - 純正メディア プレーヤーで ProRes などを開くための窓なしプログラム。
//
//   MovPlay.exe <動画>        純正で再生できるならそのまま渡す。できなければ変換しながら純正へ流し込む
//                              （ファイルは作らない。再生バー・シークも使える。メディア プレーヤーを閉じると終わる）
//   MovPlay.exe --clear-cache  変換した動画（流し込みが使えないときの予備のキャッシュ）を削除する
//   MovPlay.exe --redirect-on  純正メディア プレーヤーの「開く」を MovPlay.exe 経由にする（元の値は保存）
//   MovPlay.exe --redirect-off 純正メディア プレーヤーの「開く」を元に戻す
//   MovPlay.exe --repair       メディア プレーヤーの更新で戻っていたら、もう一度 MovPlay.exe 経由にする
//
// 常駐はしない。設定は HKCU\Software\MovPlay（インストーラーが書き込む）。

#define _CRT_RAND_S
#include <stdlib.h>
#include <winsock2.h>
#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <appmodel.h>
#include <dxgi.h>
#pragma comment(lib, "dxgi.lib")
#include <oledb.h>
#include <msdasc.h>
#include <cstddef>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <atomic>
#include <string>
#include <vector>
#include <map>
#include <deque>
#include <cmath>
#include <cwctype>
#include <algorithm>
#include "Inproc.h"   // 透過の合成を MovPlay の中で行う（FFmpeg の DLL を実行時に読む）

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "oledb.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using std::wstring;
using std::string;
using std::vector;

static const wchar_t* kTitle = L"メディア プレーヤー";
static const wchar_t* kAumid = L"Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic";
static const wchar_t* kPlayerFamily = L"Microsoft.ZuneMusic_8wekyb3d8bbwe";
static const wchar_t* kKey = L"Software\\MovPlay";
static const wchar_t* kCacheVer = L"v11";   // 変換の中身を変えたら上げる（古い色のキャッシュを使わない）
static const int kCacheDays = 2;
static const int kMaxLong = 1920, kMaxShort = 1080, kMaxFps = 60, kCrf = 21;
static const wchar_t* kMaxRate = L"12M";

// ===== 小道具 =====
static string ToUtf8(const wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static wstring Lower(wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }
static wstring Num(double v, int prec = 3) {   // 末尾の 0 を落とした小数（小数点は常に「.」）
    wchar_t b[64];
    swprintf_s(b, L"%.*f", prec, v);
    wstring s = b;
    if (s.find(L'.') != wstring::npos) {
        while (s.back() == L'0') s.pop_back();
        if (s.back() == L'.') s.pop_back();
    }
    return s;
}
static wstring Byte(DWORD rgb, int shift) { return std::to_wstring((rgb >> shift) & 0xFF); }
static void Add(vector<wstring>& a, const vector<wstring>& b) { a.insert(a.end(), b.begin(), b.end()); }
static bool Exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static wstring AppDir() {
    wchar_t* p = nullptr;
    wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) { d = p; CoTaskMemFree(p); }
    return d + L"\\MovPlay";
}
static wstring ExePath() {
    wchar_t b[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, b, MAX_PATH * 2);
    return b;
}
static bool WriteUtf8File(const wstring& path, const string& text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    BOOL ok = WriteFile(h, text.data(), (DWORD)text.size(), &w, nullptr);
    CloseHandle(h);
    return ok && w == text.size();
}

// テスト用: MOVPLAY_TEST_OUT が指定されていたら、開く代わりに結果をそのファイルへ書く
static const wstring& TestOut() {
    static const wstring path = [] {
        wchar_t b[MAX_PATH * 2] = {};
        return GetEnvironmentVariableW(L"MOVPLAY_TEST_OUT", b, MAX_PATH * 2) ? wstring(b) : wstring();
    }();
    return path;
}
static void ShowMessage(const wstring& text, UINT icon = MB_ICONWARNING) {
    if (!TestOut().empty()) { WriteUtf8File(TestOut(), ToUtf8(L"MESSAGE:" + text)); return; }
    MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | icon | MB_SETFOREGROUND);
}

// ===== レジストリ =====
static DWORD ReadDword(HKEY k, const wchar_t* name, DWORD def) {
    DWORD v = 0, sz = sizeof(v), type = 0;
    return RegQueryValueExW(k, name, nullptr, &type, (BYTE*)&v, &sz) == ERROR_SUCCESS && type == REG_DWORD ? v : def;
}
static wstring ReadString(HKEY k, const wchar_t* name) {
    wchar_t buf[2048] = {};
    DWORD sz = sizeof(buf) - sizeof(wchar_t), type = 0;
    if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) return buf;
    return L"";
}
static void SetString(HKEY k, const wchar_t* name, const wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
// 値を型ごとそのまま写す（無ければ何もしない）
static bool CopyValue(HKEY from, HKEY to, const wchar_t* name) {
    DWORD type = 0, sz = 0;
    if (RegQueryValueExW(from, name, nullptr, &type, nullptr, &sz) != ERROR_SUCCESS) return false;
    vector<BYTE> data(sz);
    RegQueryValueExW(from, name, nullptr, &type, data.data(), &sz);
    RegSetValueExW(to, name, 0, type, data.data(), sz);
    return true;
}
static bool Flag(const wchar_t* name) {   // HKCU\Software\MovPlay の 0/1 の設定
    HKEY k;
    DWORD v = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKey, 0, KEY_READ, &k) == ERROR_SUCCESS) { v = ReadDword(k, name, 0); RegCloseKey(k); }
    return v != 0;
}

// ===== 設定 =====
struct Settings {
    wstring ffmpeg, ffprobe;
    DWORD checkDark1 = 0x2D2C2F, checkDark2 = 0x3A393D, checkLight1 = 0xFFFFFF, checkLight2 = 0xB9B9B9;
    DWORD bgDark = 0x2D2C2F, nearDist = 48, darkLuma = 40, nearRatioPct = 25, checkRows = 24;
};
static Settings LoadSettings() {
    Settings s;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKey, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        s.ffmpeg = ReadString(k, L"FFmpeg");
        s.ffprobe = ReadString(k, L"FFprobe");
        const std::pair<const wchar_t*, DWORD*> values[] = {
            { L"CheckDark1", &s.checkDark1 }, { L"CheckDark2", &s.checkDark2 }, { L"CheckLight1", &s.checkLight1 }, { L"CheckLight2", &s.checkLight2 },
            { L"BgDark", &s.bgDark }, { L"NearDist", &s.nearDist }, { L"DarkLuma", &s.darkLuma }, { L"NearRatioPct", &s.nearRatioPct },
            { L"CheckRows", &s.checkRows },
        };
        for (auto& v : values) *v.second = ReadDword(k, v.first, *v.second);
        RegCloseKey(k);
    }
    // 見つからなければ exe の隣の ffmpeg フォルダー
    wstring dir = ExePath();
    dir = dir.substr(0, dir.find_last_of(L'\\')) + L"\\ffmpeg\\";
#ifdef _M_IX86
    // x86 test builds run alongside the x64 install under WOW64. Keep their tools separate.
    if (!TestOut().empty()) { s.ffmpeg.clear(); s.ffprobe.clear(); }
#endif
    if (s.ffmpeg.empty() || !Exists(s.ffmpeg)) s.ffmpeg = dir + L"ffmpeg.exe";
    if (s.ffprobe.empty() || !Exists(s.ffprobe)) s.ffprobe = dir + L"ffprobe.exe";
    if (s.checkRows == 0) s.checkRows = 24;
    return s;
}

// ===== 子プロセス（窓なし） =====
static wstring Quote(const wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == wstring::npos) return a;
    wstring r = L"\"";
    size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { bs++; continue; }
        if (c == L'"') { r.append(bs * 2 + 1, L'\\'); r += L'"'; bs = 0; continue; }
        r.append(bs, L'\\'); bs = 0; r += c;
    }
    r.append(bs * 2, L'\\');
    return r + L"\"";
}
// 窓なしで起動する。rd を渡すと標準出力をそこから読める。失敗なら nullptr
static HANDLE Spawn(const wstring& exe, const vector<wstring>& args, HANDLE* rd, DWORD capacity=1u<<20, HANDLE* inWr=nullptr) {
    // 同時に起動すると、子プロセスが別のスレッドの書き込み口まで受け継ぎ、読み手が終わりを受け取れなくなる。
    // 受け継げるハンドルを作ってから閉じるまでを、1 度に 1 つだけにする
    static std::mutex spawnLock;
    std::lock_guard<std::mutex> spawnGuard(spawnLock);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE wr = nullptr;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (rd) {
        if (!CreatePipe(rd, &wr, &sa, capacity)) { CloseHandle(nul); return nullptr; }
        SetHandleInformation(*rd, HANDLE_FLAG_INHERIT, 0);
    }
    // inWr を渡すと、子の標準入力へ書き込める（MovPlay の中で合成した映像を渡す）
    HANDLE inRd = nullptr;
    if (inWr) {
        if (!CreatePipe(&inRd, inWr, &sa, 1u << 22)) { if (rd) { CloseHandle(*rd); *rd = nullptr; CloseHandle(wr); } CloseHandle(nul); return nullptr; }
        SetHandleInformation(*inWr, HANDLE_FLAG_INHERIT, 0);
    }
    wstring cmd = Quote(exe);
    for (auto& a : args) cmd += L' ' + Quote(a);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRd ? inRd : nul;
    si.hStdError = nul;
    // 試験のときだけ: MOVPLAY_FFERR があれば子のエラー表示をそのファイルに足す
    HANDLE errFile = nullptr;
    {
        wchar_t ep[MAX_PATH] = {};
        if (!TestOut().empty() && GetEnvironmentVariableW(L"MOVPLAY_FFERR", ep, MAX_PATH)) {
            errFile = CreateFileW(ep, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, 0, nullptr);
            if (errFile != INVALID_HANDLE_VALUE) si.hStdError = errFile; else errFile = nullptr;
        }
    }
    si.hStdOutput = rd ? wr : nul;
    PROCESS_INFORMATION pi = {};
    // 優先度は少し下げる（メディア プレーヤーの起動や画面の動きを先にさせ、開くまでを速くする。計算の中身は同じ）
    BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
    if (wr) CloseHandle(wr);
    if (inRd) CloseHandle(inRd);
    if (errFile) CloseHandle(errFile);
    CloseHandle(nul);
    if (!ok) { if (rd) { CloseHandle(*rd); *rd = nullptr; } if (inWr && *inWr) { CloseHandle(*inWr); *inWr = nullptr; } return nullptr; }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
// 標準出力を受け取りたいときは out を渡す。戻り値は終了コード（起動できなければ -1）
static int Run(const wstring& exe, const vector<wstring>& args, vector<BYTE>* out = nullptr, size_t maxBytes = 256u << 20) {
    HANDLE rd = nullptr;
    HANDLE proc = Spawn(exe, args, out ? &rd : nullptr, 65536);
    if (!proc) return -1;
    if (out) {
        BYTE b[65536];
        DWORD got = 0;
        while (ReadFile(rd, b, sizeof(b), &got, nullptr) && got)
            if (out->size() + got <= maxBytes) out->insert(out->end(), b, b + got);
        CloseHandle(rd);
    }
    WaitForSingleObject(proc, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(proc, &code);
    CloseHandle(proc);
    return (int)code;
}

// ===== 動画の情報 =====
struct Info {
    bool hasVideo = false, audio = false, alpha = false;
    string codec, pix, fieldOrder;
    string rate;   // 元のコマの速さ（ffprobe の文字のまま。例 30000/1001）
    string primaries, transfer, matrix;   // 元の動画の「原色の種類」と「明るさの曲線」の印（出力にそのまま付ける）
    int w = 0, h = 0, rotate = 0;
    double sar = 1.0, fps = 30.0, duration = 0.0;
    vector<wstring> inArgs;   // VP8/VP9 の透過は libvpx で読む
};
static double ParseRate(const char* r) {
    int a = 0, b = 0;
    if (sscanf_s(r, "%d/%d", &a, &b) == 2) return b > 0 ? (double)a / b : 0.0;
    return atof(r);
}
static Info Probe(const Settings& s, const wstring& src) {
    Info info;
    vector<BYTE> out;
    Run(s.ffprobe, { L"-v", L"error", L"-show_entries",
        L"format=duration:stream=codec_type,codec_name,pix_fmt,width,height,sample_aspect_ratio,r_frame_rate,avg_frame_rate,field_order,color_primaries,color_transfer,color_space:stream_tags=alpha_mode:stream_side_data=rotation",
        L"-of", L"default", L"-i", src }, &out, 1 << 20);
    // All views point into out. Terminate it before taking pointers, never resize afterwards.
    out.push_back(0);
    enum Key { type, codec, width, height, pix, field, prim, transfer, matrix, rotation, sar, avg, rate, alpha, count };
    static const char* const names[count] = {
        "codec_type","codec_name","width","height","pix_fmt","field_order","color_primaries",
        "color_transfer","color_space","rotation","sample_aspect_ratio","avg_frame_rate",
        "r_frame_rate","TAG:alpha_mode"
    };
    const char* values[count]={};
    auto accept = [&] {
        for (auto& v:values) if (!v) v="";
        if (strcmp(values[type],"audio")==0) info.audio=true;
        if (info.hasVideo || strcmp(values[type],"video")!=0) return;
        const int w=atoi(values[width]), h=atoi(values[height]);
        if (w<=0 || h<=0) return;
        info.hasVideo=true;
        info.w=w; info.h=h;
        info.codec=values[codec]; info.pix=values[pix];
        info.fieldOrder=values[field]; info.primaries=values[prim];
        info.transfer=values[transfer]; info.matrix=values[matrix];
        info.rotate=atoi(values[rotation]);
        int a=0,b=0;
        if (sscanf_s(values[sar],"%d:%d",&a,&b)==2 && a>0 && b>0) info.sar=(double)a/b;
        double f=ParseRate(values[avg]);
        info.rate=values[avg];
        if(f<=0 || f>240) { f=ParseRate(values[rate]); info.rate=values[rate]; }
        if(f<=0 || f>240) info.rate.clear();
        info.fps=f<=0 || f>240 ? 30 : f;
        const bool vpxAlpha=strcmp(values[alpha],"1")==0;
        for (auto p : { "yuva", "rgba", "bgra", "argb", "abgr", "gbrap", "ya", "pal8" })
            if (info.pix.rfind(p, 0) == 0) info.alpha = true;
        if (vpxAlpha) {
            info.alpha = true;
            if (info.codec == "vp9") info.inArgs = { L"-c:v", L"libvpx-vp9" };
            if (info.codec == "vp8") info.inArgs = { L"-c:v", L"libvpx" };
        }
    };
    bool stream=false, format=false;
    char* context=nullptr;
    for(char* line=strtok_s((char*)out.data(),"\r\n",&context);line;line=strtok_s(nullptr,"\r\n",&context)){
        if(line[0]=='['){
            if(!strcmp(line,"[STREAM]")){ stream=true; std::fill_n(values,count,nullptr); }
            else if(!strcmp(line,"[/STREAM]")){ if(stream) accept(); stream=false; }
            else if(!strcmp(line,"[FORMAT]")) format=true;
            else if(!strcmp(line,"[/FORMAT]")) format=false;
            continue;
        }
        char* value=strchr(line,'=');
        if(!value) continue;
        *value++=0;
        if(format && !strcmp(line,"duration")) info.duration=atof(value);
        if(!stream) continue;
        for(int k=0;k<count;++k) {
            if(!values[k] && names[k][0]==line[0] && !strcmp(names[k],line)){values[k]=value; break;}
        }
    }
    return info;
}

static bool HasPackage(const wchar_t* family) {
    UINT32 count = 0, len = 0;
    LONG r = GetPackagesByPackageFamily(family, &count, nullptr, &len, nullptr);
    return (r == ERROR_SUCCESS || r == ERROR_INSUFFICIENT_BUFFER) && count > 0;
}
// 純正メディア プレーヤーがそのまま再生できるか
static bool IsNative(const Info& i, const wstring& ext) {
    if (i.alpha) return false;
    static const wchar_t* ok[] = { L".mp4", L".m4v", L".mov", L".mkv", L".webm", L".avi", L".wmv", L".3gp", L".ts", L".m2ts", L".mts" };
    if (std::none_of(std::begin(ok), std::end(ok), [&](const wchar_t* e) { return ext == e; })) return false;
    const string& p = i.pix;
    const bool p420 = p == "yuv420p" || p == "yuvj420p";
    const bool p420x = p == "yuv420p" || p == "yuv420p10le";
    if (i.codec == "h264") return p420;
    if (i.codec == "hevc") return p420x && HasPackage(L"Microsoft.HEVCVideoExtension_8wekyb3d8bbwe");
    if (i.codec == "av1") return p420x && HasPackage(L"Microsoft.AV1VideoExtension_8wekyb3d8bbwe");
    if (i.codec == "vp9") return p420x && HasPackage(L"Microsoft.VP9VideoExtensions_8wekyb3d8bbwe");
    if (i.codec == "vp8") return p == "yuv420p" && HasPackage(L"Microsoft.WebMediaExtensions_8wekyb3d8bbwe");
    if (i.codec == "mpeg4") return p == "yuv420p";
    return i.codec == "wmv3";
}

// ===== 純正メディア プレーヤーで開く =====
static void WaitUntilFree(const wstring& file) {
    // 書き込み直後は ffmpeg やウイルス対策の検査がファイルを掴んでいて、純正が開けないことがある
    for (int n = 0; n < 100; n++) {
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return; }
        Sleep(100);
    }
}
static void OpenInPlayer(const wstring& file) {
    if (!TestOut().empty()) { WriteUtf8File(TestOut(), ToUtf8(L"OPEN:" + file)); return; }
    IShellItem* item = nullptr;
    IShellItemArray* arr = nullptr;
    IApplicationActivationManager* aam = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
        SUCCEEDED(SHCreateShellItemArrayFromShellItem(item, IID_PPV_ARGS(&arr))) &&
        SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&aam)))) {
        DWORD pid = 0;
        aam->ActivateForFile(kAumid, arr, L"open", &pid);
    }
    if (aam) aam->Release();
    if (arr) arr->Release();
    if (item) item->Release();
}

// ===== 純正の「開く」を MovPlay.exe 経由にする =====
// 純正メディア プレーヤーの関連付け（HKCU\Software\Classes\AppX...）の shell\open を書き換える。
// 元の値は HKCU\Software\MovPlay\Redirect\<ProgID> に保存し、--redirect-off で戻す。
static const wchar_t* kVerbValues[] = { L"ActivatableClassId", L"PackageId", L"ContractId", L"DesiredInitialViewState" };
static vector<wstring> PlayerProgIds() {
    // 動画の拡張子に登録されている、純正メディア プレーヤーの関連付けだけを対象にする
    const wchar_t* exts[] = { L".mov", L".mp4", L".m4v", L".mkv", L".webm", L".avi", L".wmv", L".3gp", L".3g2", L".ts", L".m2ts", L".mts",
                              L".mpg", L".mpeg", L".ogv", L".mxf", L".flv", L".vob", L".dv" };
    vector<wstring> ids;
    for (auto ext : exts) {
        HKEY k;
        if (RegOpenKeyExW(HKEY_CLASSES_ROOT, (wstring(ext) + L"\\OpenWithProgids").c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        wchar_t name[256];
        for (DWORD i = 0, n = 256; RegEnumValueW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; i++, n = 256) {
            const wstring id = name;
            if (id.rfind(L"AppX", 0) != 0 || std::find(ids.begin(), ids.end(), id) != ids.end()) continue;
            HKEY a;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + id + L"\\Application").c_str(), 0, KEY_READ, &a) == ERROR_SUCCESS) {
                if (ReadString(a, L"AppUserModelID") == kAumid) ids.push_back(id);
                RegCloseKey(a);
            }
        }
        RegCloseKey(k);
    }
    return ids;
}
static void ApplyRedirect() {
    bool changed = false;
    // 行き先はインストールした MovPlay.exe（別の場所のコピーが動いても、そちらに書き換えない）
    wstring exe;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKey, 0, KEY_READ, &k) == ERROR_SUCCESS) { exe = ReadString(k, L"Exe"); RegCloseKey(k); }
    if (exe.empty() || !Exists(exe)) exe = ExePath();
    const wstring cmd = L"\"" + exe + L"\" \"%1\"";
    for (auto& id : PlayerProgIds()) {
        HKEY v, c = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + id + L"\\Shell\\open").c_str(), 0, KEY_READ | KEY_WRITE, &v) != ERROR_SUCCESS) continue;
        RegCreateKeyExW(v, L"command", 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &c, nullptr);
        const bool native = !ReadString(v, L"ActivatableClassId").empty() || (c && !ReadString(c, L"DelegateExecute").empty());
        const bool ours = c && ReadString(c, L"") == cmd;
        if (native || !ours) {
            HKEY b;   // 純正の値を保存（更新後に戻っていた場合は新しい値で上書き）
            if (native && RegCreateKeyExW(HKEY_CURRENT_USER, (wstring(kKey) + L"\\Redirect\\" + id).c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &b, nullptr) == ERROR_SUCCESS) {
                for (auto name : kVerbValues) CopyValue(v, b, name);
                if (c) SetString(b, L"DelegateExecute", ReadString(c, L"DelegateExecute"));
                RegCloseKey(b);
            }
            for (auto name : kVerbValues) RegDeleteValueW(v, name);
            if (c) { RegDeleteValueW(c, L"DelegateExecute"); SetString(c, L"", cmd); }
            changed = true;
        }
        // エクスプローラーで何本選んでも「開く」で全部開けるようにする（純正と同じ）
        if (ReadString(v, L"MultiSelectModel") != L"Player") SetString(v, L"MultiSelectModel", L"Player");
        if (c) RegCloseKey(c);
        RegCloseKey(v);
    }
    if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
static wstring PlayerPackageFullName() {
    UINT32 count = 0, len = 0;
    if (GetPackagesByPackageFamily(kPlayerFamily, &count, nullptr, &len, nullptr) != ERROR_INSUFFICIENT_BUFFER || !count) return L"";
    vector<PWSTR> names(count);
    vector<wchar_t> buf(len);
    if (GetPackagesByPackageFamily(kPlayerFamily, &count, names.data(), &len, buf.data()) != ERROR_SUCCESS) return L"";
    return names[0];
}
static void RemoveRedirect() {
    const wstring root = wstring(kKey) + L"\\Redirect";
    HKEY r;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, root.c_str(), 0, KEY_READ, &r) != ERROR_SUCCESS) return;
    vector<wstring> ids;
    wchar_t name[256];
    for (DWORD i = 0, n = 256; RegEnumKeyExW(r, i, name, &n, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; i++, n = 256) ids.push_back(name);
    RegCloseKey(r);
    const wstring pkg = PlayerPackageFullName();
    for (auto& id : ids) {
        HKEY b, v, c;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, (root + L"\\" + id).c_str(), 0, KEY_READ, &b) != ERROR_SUCCESS) continue;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + id + L"\\Shell\\open").c_str(), 0, KEY_READ | KEY_WRITE, &v) == ERROR_SUCCESS) {
            RegDeleteValueW(v, L"MultiSelectModel");
            for (auto vn : kVerbValues)
                if (CopyValue(b, v, vn) && wcscmp(vn, L"PackageId") == 0 && !pkg.empty()) SetString(v, vn, pkg);   // 更新後の版に合わせる
            if (RegOpenKeyExW(v, L"command", 0, KEY_READ | KEY_WRITE, &c) == ERROR_SUCCESS) {
                RegDeleteValueW(c, nullptr);
                const wstring de = ReadString(b, L"DelegateExecute");
                if (!de.empty()) SetString(c, L"DelegateExecute", de);
                RegCloseKey(c);
            }
            RegCloseKey(v);
        }
        RegCloseKey(b);
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, root.c_str());
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// ===== キャッシュ（流し込みが使えないときの予備） =====
static ULONGLONG FileTimeU(const FILETIME& f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }
static void DeleteTree(const wstring& dir) {
    wstring from = dir + L'\0';   // 二重の終端が必要
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}
// フォルダーの中身を 1 つずつ渡す（. と .. は除く）
template <class F> static void ForEachEntry(const wstring& dir, F f) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) f(fd);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static ULONGLONG TreeSize(const wstring& dir) {
    ULONGLONG total = 0;
    ForEachEntry(dir, [&](const WIN32_FIND_DATAW& fd) {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) total += TreeSize(dir + L"\\" + fd.cFileName);
        else total += ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    });
    return total;
}
static void CleanCache(const wstring& cache) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG limit = (ULONGLONG)kCacheDays * 24 * 3600 * 10000000ULL;
    ForEachEntry(cache, [&](const WIN32_FIND_DATAW& fd) {
        if (FileTimeU(now) - FileTimeU(fd.ftLastWriteTime) <= limit) return;
        const wstring p = cache + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) DeleteTree(p); else DeleteFileW(p.c_str());
    });
}
static void Touch(const wstring& dir) {
    HANDLE h = CreateFileW(dir.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(h, nullptr, nullptr, &now);
    CloseHandle(h);
}

// ===== 透過素材の解析 =====
struct AlphaInfo { bool light = false, premult = false; };
// Use process affinity so a restricted process keeps the same CPU budget.
static unsigned CpuBudget() {
    static const unsigned count=[] {
        DWORD_PTR mask=0, system=0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &mask, &system) || !mask) return 2u;
        unsigned n=0;
        for (;mask;mask &= mask-1) ++n;
        return n;
    }();
    return count;
}
static AlphaInfo AnalyzeAlpha(const Settings& s, const wstring& src, const Info& i) {
    AlphaInfo r;
    // 動画全体を読むと重いので、何か所かのコマだけを同時に取り出す（それぞれ 1 コマ分しか読まない）
    const int samples = i.duration > 0 ? 6 : 1;
    vector<vector<BYTE>> parts(samples);
    vector<std::thread> threads;
    const int workers = (std::min)(samples, CpuBudget() <= 4 ? 2 : 4);
    for (int worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            for (int k=worker; k<samples; k+=workers) {
                const double at = i.duration > 0 ? i.duration * (k + 0.5) / samples : 0.0;
                vector<wstring> args = { L"-hide_banner", L"-loglevel", L"error", L"-nostdin",
                                         L"-threads", L"1", L"-filter_threads", L"1" };
                Add(args, i.inArgs);
                Add(args, { L"-ss", Num(at), L"-i", src, L"-map", L"0:v:0", L"-an", L"-frames:v", L"1",
                            L"-vf", L"scale=128:-2:flags=neighbor,format=rgba", L"-threads", L"1", L"-f", L"rawvideo", L"-" });
                Run(s.ffmpeg, args, &parts[k], 8u << 20);
            }
        });
    }
    for (auto& t : threads) t.join();
    // Keep the original sample buffers. Early exit on the first straight-alpha pixel.
    bool semi = false, pm = true;
    for (const auto& part : parts) {
        for (size_t k=0; k+3<part.size(); k+=4) {
            const BYTE* pixel=part.data()+k;
            const int a=pixel[3];
            if (a<=8 || a>=250) continue;
            semi=true;
            if (pixel[0]>a+2 || pixel[1]>a+2 || pixel[2]>a+2) { pm=false; break; }
        }
        if (!pm) break;
    }
    r.premult = semi && pm;

    const int r0 = (s.bgDark >> 16) & 0xFF, g0 = (s.bgDark >> 8) & 0xFF, b0 = s.bgDark & 0xFF;
    const int nd2 = (int)(s.nearDist * s.nearDist);
    size_t opaque = 0, nearCount = 0;
    for (const auto& b : parts) for (size_t k=0; k+3<b.size(); k+=4) {
        const int a = b[k + 3];
        if (a < 96) continue; // Only the checker choice uses this threshold. Never alter frame alpha.
        int R=b[k], G=b[k+1], B=b[k+2];
        if (r.premult) { R=(std::min)(255,R*255/a); G=(std::min)(255,G*255/a); B=(std::min)(255,B*255/a); }
        ++opaque;
        const int dr=R-r0, dg=G-g0, db=B-b0;
        if (dr*dr+dg*dg+db*db < nd2 || 0.299*R+0.587*G+0.114*B < s.darkLuma) ++nearCount;
    }
    r.light = opaque > 0 && nearCount * 100 >= opaque * s.nearRatioPct;
    return r;
}

// ===== 変換の中身（流し込みとキャッシュで共通） =====
struct Job {
    Settings s;
    Info i;
    wstring src, name, base, vf;
    wstring prim = L"bt709", trc = L"bt709";   // 出力に付ける原色の種類と明るさの曲線（Prepare が元の動画から決める）
    double fps = 30;
    // 透過の合成を MovPlay の中で行うときの材料（Prepare が作る）。合成の前後は今の ffmpeg と同じフィルターの文字列
    bool inproc = false;
    wstring bgChain, fgChain, tailChain;
    int tw = 0, th = 0;
};
static const vector<vector<wstring>>& Encoders() {
    static const auto choices=[] {
        bool nv=false, amd=false, intel=false;
        // DXGI also lists adapters without a connected monitor on hybrid laptops.
        IDXGIFactory1* factory=nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            IDXGIAdapter1* adapter=nullptr;
            for (UINT i=0; factory->EnumAdapters1(i,&adapter)==S_OK; ++i) {
                DXGI_ADAPTER_DESC1 desc={};
                if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                    nv |= desc.VendorId==0x10de;
                    amd |= desc.VendorId==0x1002;
                    intel |= desc.VendorId==0x8086;
                }
                adapter->Release();
            }
            factory->Release();
        }
        const wstring q = std::to_wstring(kCrf + 2);
        vector<vector<wstring>> result;
        if (!TestOut().empty() && GetEnvironmentVariableW(L"MOVPLAY_TEST_MF", nullptr, 0)) { nv=amd=false; intel=true; }
        const bool unknown=!nv && !amd && !intel;
        // NVIDIA は p3（p4 と画質の差 0.01 dB 以下・1 コマ 2.4 → 1.7 ms。合成の高速化の計算式.md 第 12 節）
        if (nv || unknown) result.push_back({ L"-c:v", L"h264_nvenc", L"-preset", L"p3", L"-rc", L"vbr", L"-cq", q, L"-b:v", L"0", L"-maxrate", kMaxRate, L"-bufsize", L"24M", L"-forced-idr", L"1" });
        if (amd || unknown) result.push_back({ L"-c:v", L"h264_amf", L"-rc", L"qvbr", L"-qvbr_quality_level", q, L"-maxrate", kMaxRate, L"-forced_idr", L"1" });
        if (amd || unknown) result.push_back({ L"-c:v", L"h264_amf", L"-b:v", L"6M", L"-maxrate", kMaxRate, L"-forced_idr", L"1" });
        result.push_back({ L"-c:v", L"h264_mf", L"-hw_encoding", L"1", L"-rate_control", L"quality", L"-quality", L"75", L"-pix_fmt", L"nv12" });
        result.push_back({ L"-c:v", L"h264_mf", L"-rate_control", L"quality", L"-quality", L"75", L"-pix_fmt", L"nv12" });
        return result;
    }();
    return choices;
}
// ai を渡すと解析せずにその結果で組み立てる（流し込みで、解析の終わりを待たずに変換を始めるため）
static void Prepare(Job& j, const AlphaInfo* given = nullptr) {
    const Info& i = j.i;
    // 表示サイズ（画素の縦横比・回転を反映）を上限内に収める
    double dw = i.w * i.sar, dh = i.h;
    if (std::abs(i.rotate) % 180 == 90) std::swap(dw, dh);
    const double boxW = dw >= dh ? kMaxLong : kMaxShort, boxH = dw >= dh ? kMaxShort : kMaxLong;
    const double k = (std::min)(1.0, (std::min)(boxW / dw, boxH / dh));
    const int tw = (std::max)(2, 2 * (int)std::lround(dw * k / 2)), th = (std::max)(2, 2 * (int)std::lround(dh * k / 2));
    j.fps = (std::min)(i.fps, (double)kMaxFps);

    // 下ごしらえ: インターレース解除 → フレームレート上限 → 縮小
    wstring pre;
    if (i.fieldOrder == "tt" || i.fieldOrder == "bb" || i.fieldOrder == "tb" || i.fieldOrder == "bt") pre += L"bwdif=mode=send_frame,";
    if (i.fps > kMaxFps) pre += L"fps=" + std::to_wstring(kMaxFps) + L",";
    // 縮小と同時に、色の計算式を BT.709（出力の印）へ正確な丸めで変換する。
    // 任せると ffmpeg が最後に自動で挟む変換の丸めで、SD や RGB の素材が最大 4/255 ほど暗く・青緑寄りになるため
    // Preserve tagged matrices. For untagged HD YUVA only, make the BT.709 assumption explicit.
    const bool planarAlpha=i.pix.rfind("yuva",0)==0;
    const bool deep=planarAlpha && (i.pix.find("p10")!=string::npos ||
        i.pix.find("p12")!=string::npos || i.pix.find("p16")!=string::npos);
    const bool guess709=planarAlpha && i.h>576 && (i.matrix.empty() || i.matrix=="unknown");
    pre += L"scale=" + std::to_wstring(tw) + L":" + std::to_wstring(th) +
           L":flags=lanczos+accurate_rnd+full_chroma_int" + (guess709 ? L":in_color_matrix=bt709" : L"") +
           L":out_color_matrix=bt709:out_range=tv,setsar=1";
    // 原色の種類と明るさの曲線は元の動画の印をそのまま付ける（分からないときは HD の標準 bt709）。
    // 付けないと出力では「不明」になり、プレーヤーの推測で色が変わりうる
    auto known = [](const string& v, std::initializer_list<const char*> ok) {
        for (auto o : ok) if (v == o) return true;
        return false;
    };
    // 原色・曲線の印が無い SD（BT.601 の計算式）の素材は、SD の標準（smpte170m）とみなす
    const bool sd = i.matrix == "smpte170m" || i.matrix == "bt470bg" || (i.matrix.empty() || i.matrix == "unknown") && i.h <= 576;
    const string guess = sd ? "smpte170m" : "bt709";
    const string prim = known(i.primaries, { "bt709", "smpte170m", "bt470bg", "bt470m", "smpte240m", "bt2020", "film", "smpte431", "smpte432" }) ? i.primaries : guess;
    const string trc = known(i.transfer, { "bt709", "smpte170m", "bt470bg", "bt470m", "smpte240m", "bt2020-10", "bt2020-12", "smpte2084", "arib-std-b67", "iec61966-2-1", "linear", "gamma22", "gamma28" }) ? i.transfer : guess;
    j.prim = wstring(prim.begin(), prim.end());
    j.trc = wstring(trc.begin(), trc.end());
    const wstring tags = L",setparams=color_primaries=" + j.prim + L":color_trc=" + j.trc + L":colorspace=bt709:range=tv";

    if (!i.alpha) { j.vf = L"[0:v:0]" + pre + L",format=yuv420p" + tags + L"[v]"; return; }
    // 透過付きはチェック柄の上に合成（模様は 1 枚だけ作って繰り返す）
    const Settings& s = j.s;
    const AlphaInfo ai = given ? *given : AnalyzeAlpha(s, j.src, i);
    const DWORD c1 = ai.light ? s.checkLight1 : s.checkDark1, c2 = ai.light ? s.checkLight2 : s.checkDark2;
    // Evaluate only one RGB pixel per square, then replicate exactly and trim the edges.
    const int sq = (std::max)(4, (int)std::lround((double)th / s.checkRows));
    const int cols = 2*((tw+2*sq-1)/(2*sq)), rows = 2*((th+2*sq-1)/(2*sq));
    auto checker = [&](int shift) {
        return L"if(mod(X+Y,2)," + Byte(c2, shift) + L"," + Byte(c1, shift) + L")";
    };
    // Do not round the source alpha before compositing high-bit-depth YUVA.
    const wstring depth=deep ? L"10le" : L"";
    wstring fg=L"format=yuva444p"+depth;
    if(ai.premult) {
        const wstring storage=planarAlpha ? fg : L"format=gbrap";
        fg=storage+L",setparams=alpha_mode=premultiplied,unpremultiply=inplace=1,"+fg;
    }
    const wstring bgChain = L"color=c=black:s=" + std::to_wstring(cols) + L"x" + std::to_wstring(rows) + L":r=" + Num(j.fps) + L",format=rgb24,trim=end_frame=1," +
           L"geq=r='" + checker(16) + L"':g='" + checker(8) + L"':b='" + checker(0) + L"',format=rgb24," +   // geq の後に rgb24 が無いと透過が消える
           L"scale=" + std::to_wstring(cols*sq) + L":" + std::to_wstring(rows*sq) + L":flags=neighbor,format=rgb24," +
           L"crop=" + std::to_wstring(tw) + L":" + std::to_wstring(th) + L":0:0,setsar=1," +
           L"format=yuv444p" + depth;
    // 10 ビットの平面の透過（ProRes 4444 など）は、合成を MovPlay の中で行う（合成の高速化の計算式.md）。
    // 回転・インターレース・コマの間引き・libvpx の読み込みがあるものは今の ffmpeg のまま
    j.inproc = deep && planarAlpha && i.inArgs.empty() && i.rotate == 0 && i.fps <= kMaxFps && !i.rate.empty() &&
               pre.find(L"bwdif") == wstring::npos && pre.find(L"fps=") == wstring::npos;
    j.bgChain = bgChain; j.fgChain = pre + L"," + fg; j.tailChain = L"format=yuv420p" + tags; j.tw = tw; j.th = th;
    j.vf = bgChain + L",loop=loop=-1:size=1,setpts=N[bg];" +   // 背景の時刻は整数のコマ番号（N/FRAME_RATE/TB は切り捨てで 1 つずれ、前景が 1 コマ遅れるコマが出ていた）
           L"[0:v:0]" + pre + L"," + fg + L"[fg];" +
           L"[bg][fg]overlay=shortest=1:alpha=straight:format=yuv444" + (deep ? L"p10" : L"") +
           L",format=yuv420p" + tags + L"[v]";
}
// ffmpeg の引数: 入力（start 秒から）→ 映像・音声の割り当て → 余計な情報（字幕・データ・チャプター・メタデータ）を捨てる
static vector<wstring> ConvertArgs(const Job& j, const vector<wstring>& seek, const vector<wstring>& limit, const vector<wstring>& encoder) {
    vector<wstring> a = { L"-hide_banner", L"-loglevel", L"error", L"-nostdin", L"-y" };
    if (CpuBudget() <= 4) Add(a, { L"-threads", std::to_wstring(CpuBudget()), L"-filter_complex_threads", std::to_wstring(CpuBudget()) });
    Add(a, j.i.inArgs);
    Add(a, seek);
    Add(a, { L"-i", j.src, L"-filter_complex", j.vf, L"-map", L"[v]" });
    if (j.i.audio) Add(a, { L"-map", L"0:a:0", L"-c:a", L"aac", L"-b:a", L"160k", L"-ac", L"2", L"-ar", L"48000" });
    Add(a, limit);
    Add(a, encoder);
    Add(a, { L"-sn", L"-dn", L"-map_metadata", L"-1", L"-map_chapters", L"-1", L"-metadata", L"title=" + j.base,
             L"-color_primaries", j.prim, L"-color_trc", j.trc, L"-colorspace", L"bt709", L"-color_range", L"tv" });
    return a;
}

// ===== 流し込み（変換しながらメディア プレーヤーへ配る） =====
// 長さの入った目次（HLS）を渡し、区間（数秒ずつ）を配る。ディスクには書かない。
// ffmpeg は 1 回だけ起動して続けて変換させ、出てきたデータを区間の切れ目（キーフレーム）で切り分ける。
// （区間ごとに起動し直すと、そのたびにエンコーダーの準備で 0.3 秒ほどかかるため）
struct Segment { bool ok = false; vector<BYTE> data; };
// 診断用: 環境変数 MOVPLAY_LOG にファイルの場所を入れたときだけ、配信の要求を書き残す（ふだんは何もしない）
static void DiagLog(const string& s) {
    static const wstring path = [] {
        wchar_t b[MAX_PATH] = {};
        return GetEnvironmentVariableW(L"MOVPLAY_LOG", b, MAX_PATH) ? wstring(b) : wstring();
    }();
    if (path.empty()) return;
    char t[32];
    sprintf_s(t, "%llu ", GetTickCount64());
    const string line = t + s + "\r\n";
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(h, line.data(), (DWORD)line.size(), &w, nullptr);
    CloseHandle(h);
}
class Streamer {
public:
    Job j;
    string token, playlist, listName;   // listName = 目次のアドレスの最後（動画の名前を % で書いたもの）
    vector<double> starts, lens;
    std::atomic<ULONGLONG> last{ GetTickCount64() };

    void Setup() {
        // 出だしをすぐ見せるため、最初は 1 秒・1 秒・2 秒と短く、その先は 4 秒ずつ。切れ目はコマの境目にそろえる
        const double unit = 1.0 / j.fps, dur = j.i.duration;
        const double plan[] = { 1.0, 1.0, 2.0 };
        for (double t = 0; t < dur - 1e-3;) {
            const double target = starts.size() < 3 ? plan[starts.size()] : 4.0;
            double len = (std::max)(1.0, std::round(target / unit)) * unit;
            if (t + len > dur - 0.5 * unit) len = dur - t;   // 最後は残り全部
            starts.push_back(t);
            lens.push_back((std::max)(0.001, len));
            t += len;
        }
        if (starts.empty()) { starts.push_back(0); lens.push_back((std::max)(0.04, dur)); }
        char b[128];
        sprintf_s(b, "#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:0\n", (int)std::ceil(*std::max_element(lens.begin(), lens.end()) - 1e-6));
        playlist.reserve(160+lens.size()*30);
        playlist.append("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-INDEPENDENT-SEGMENTS\n").append(b);
        for (size_t i = 0; i < lens.size(); i++) {
            // Retain the same six-decimal rounding and at least one decimal digit.
            char seconds[48];
            int end=sprintf_s(seconds,"%.6f",lens[i]);
            while(end>1 && seconds[end-1]=='0' && seconds[end-2]!='.') --end;
            seconds[end]=0;
            sprintf_s(b, "#EXTINF:%s,\nseg%zu.ts\n", seconds, i);
            playlist += b;
        }
        playlist += "#EXT-X-ENDLIST\n";
    }
    int Count() const { return (int)starts.size(); }

    // 変換の中身（j.vf）を入れたら呼ぶ。見込みの中身で先に変換を始めてよい
    void Ready() {
        std::lock_guard<std::mutex> lk(m);
        ready = true;
        Ensure(want);
        cv.notify_all();
    }
    // 解析が終わったら呼ぶ。見込みと違っていたら（vf あり）作りかけを捨てて正しい中身で作り直す。
    // 確定するまではメディア プレーヤーに渡さないので、見込み違いの映像が出ることはない
    void Confirm(const wstring* vf) {
        std::lock_guard<std::mutex> lk(m);
        if (vf) { Kill(); segs.clear(); j.vf = *vf; }
        confirmed = true;
        Ensure(want);
        cv.notify_all();
    }
    bool Get(int i, std::shared_ptr<const Segment>& result) {
        std::unique_lock<std::mutex> lk(m);
        want = i;
        cv.notify_all();   // 先回りしすぎて止まっている変換を進める
        waiting++;
        cv.wait(lk, [&] { if (!confirmed) return false; Ensure(i); return segs.count(i) > 0; });
        waiting--;
        auto sg = segs[i];
        for (auto it = segs.begin(); it != segs.end();)   // 遠い区間は手放してメモリを軽く
            it = it->first < i - 1 || it->first > i + 4 ? segs.erase(it) : std::next(it);
        if (sg->ok) result = sg;
        return sg->ok;
    }
    void Stop() { std::lock_guard<std::mutex> lk(m); Kill(); }
    // しばらく使われていない: ffmpeg を止めて、作った区間も手放す（頼まれたらその場で作り直す）
    void Drop() { std::lock_guard<std::mutex> lk(m); if (waiting) return; Kill(); segs.clear(); }   // 区間を待っている要求があるうちは手放さない
    // 変換の中身を決める（1 回だけ）。speculate なら、透過の解析を待たずに見込みの中身で変換を始めておく
    void Begin(bool speculate) {
        std::call_once(begun, [&] {
            if (speculate && CpuBudget() > 4) {
                const AlphaInfo guess;
                Prepare(j, &guess);   // まだ変換は動いていないので、ロックなしで書いてよい
                Ready();
                if (j.i.alpha) {
                    const AlphaInfo ai = AnalyzeAlpha(j.s, j.src, j.i);
                    if (ai.light != guess.light || ai.premult != guess.premult) {
                        Job real = j;
                        Prepare(real, &ai);
                        Confirm(&real.vf);
                        return;
                    }
                }
                Confirm(nullptr);
            } else {
                Prepare(j);
                Ready();
                Confirm(nullptr);
            }
        });
    }
    void Serve(SOCKET c, const string& req);
    std::mutex m;
    std::once_flag begun;
    wstring m3u, folder;
    HANDLE hold = INVALID_HANDLE_VALUE;

private:
    std::condition_variable cv;
    std::map<int, std::shared_ptr<Segment>> segs;
    int want = 0;          // メディア プレーヤーが最後に頼んだ区間
    int enc = 0;           // 使えたエンコーダー（NVIDIA → AMD → Windows 標準）
    bool ready = false, confirmed = false;
    int waiting = 0;       // 区間を待っている要求の数（その間は Drop しない）
    // 動いている変換（1 つだけ）
    HANDLE proc = nullptr;
    bool alive = false;
    int next = 0;          // 次にできあがる区間
    std::atomic<unsigned> runId{ 0 };
    bool inprocOff = false;                       // MovPlay の中での合成が使えなかった（以後は今の方式）
    bool inencOff = false;                        // MovPlay の中での圧縮（NVIDIA）が使えなかった（以後は ffmpeg で圧縮）
    bool runInenc = false;                        // 動いている変換が中での圧縮か
    std::atomic<unsigned> inprocFailed{ ~0u };    // 1 コマも出せずに失敗した変換の runId
    std::atomic<unsigned> inprocDone{ ~0u };      // 中での合成が終わった変換の runId

    // 以下 m を持った状態で呼ぶ
    void Ensure(int i) {
        if (!ready || segs.count(i)) return;
        // 動いている変換がもうすぐ作るなら待つ（止めて起動し直すより速い）。中での圧縮は起動し直しが 0.1〜0.3 秒と速いので、次の区間まで待つ（先読みで行ったり来たりしないよう 1 つは待つ）
        if (alive && i >= next && i <= next + (runInenc ? 1 : 4)) return;
        Start(i, enc);
    }
    void Kill() {
        if (alive && proc) TerminateProcess(proc, 1);   // 自分で起動した ffmpeg だけを止める
        alive = false;
        proc = nullptr;
        runId++;
        cv.notify_all();   // 待っている Get（作り直す）と Read（自分の番が終わったと知る）を起こす
    }
    void Start(int i, int e) {   // 区間 i から最後まで続けて変換する ffmpeg を起動する
        Kill();
        const auto& encs = Encoders();
        if (e >= (int)encs.size()) { segs[i] = std::make_shared<Segment>(); cv.notify_all(); return; }   // どの方式でも変換できない
        const wstring ss = Num(starts[i], 6);
        wstring keys;   // 区間の頭をキーフレームにする（そこで切り分ける）
        keys.reserve((Count()-i)*8);
        for (int k=i+1;k<Count();++k) {
            if (!keys.empty()) keys.push_back(L',');
            keys += Num(starts[k]-starts[i],6);
        }
        // 透過（10 ビットの平面）は合成までを MovPlay の中で行い、できた 4:2:0 を標準入力で ffmpeg に渡す（試験で比べるときは MOVPLAY_NO_INPROC で今の方式）
        const bool useInproc = j.inproc && !inprocOff && !(!TestOut().empty() && GetEnvironmentVariableW(L"MOVPLAY_NO_INPROC", nullptr, 0));
        // NVIDIA で音の無い透過動画は、圧縮と MPEG-TS も中で行う（ffmpeg を起動しない。GPU の準備を復号と同時に進める）
        if (useInproc && !j.i.audio && !inencOff && encs[e][1] == L"h264_nvenc" && !(!TestOut().empty() && GetEnvironmentVariableW(L"MOVPLAY_NO_INENC", nullptr, 0))) {
            inproc::EncParams ep;
            ep.w = j.tw; ep.h = j.th;
            {   // -r と同じ速さ（"30/1" や "30000/1001"）
                const string& r = j.i.rate;
                const size_t sl = r.find('/');
                long long nu = _atoi64(r.c_str()), de = sl == string::npos ? 1 : _atoi64(r.c_str() + sl + 1);
                long long a = nu, b = de; while (b) { const long long t = a % b; a = b; b = t; }
                if (a > 0) { nu /= a; de /= a; }
                ep.rate = AVRational{ (int)nu, (int)de };
            }
            for (size_t x = 2; x + 1 < encs[e].size(); x += 2) {   // -preset p4 → preset=p4、-b:v 0 → b=0
                string key = ToUtf8(encs[e][x].substr(1));
                if (key == "b:v") key = "b";
                ep.opts.push_back({ key, ToUtf8(encs[e][x + 1]) });
            }
            ep.prim = ToUtf8(j.prim); ep.trc = ToUtf8(j.trc); ep.title = ToUtf8(j.base); ep.ss = ToUtf8(ss);
            for (int k = i + 1; k < Count(); ++k) {   // -force_key_frames の文字列と同じ値（小数 6 桁をそのままマイクロ秒に）
                const string t = ToUtf8(Num(starts[k] - starts[i], 6));
                const size_t dot = t.find('.');
                long long us = _atoi64(t.c_str()) * 1000000;
                if (dot != string::npos) { string fr = t.substr(dot + 1, 6); fr.resize(6, '0'); us += _atoi64(fr.c_str()); }
                ep.keys.push_back(us);
            }
            inproc::Job jb;
            jb.src = ToUtf8(j.src); jb.bg = ToUtf8(j.bgChain); jb.fg = ToUtf8(j.fgChain); jb.tail = ToUtf8(j.tailChain);
            jb.tw = j.tw; jb.th = j.th; jb.ss = starts[i]; jb.seek = i > 0;
            jb.threads = CpuBudget() <= 4 ? (int)CpuBudget() : 0;
            const wstring dir = j.s.ffmpeg.substr(0, j.s.ffmpeg.find_last_of(L'\\') + 1);
            proc = nullptr;
            alive = true;
            runInenc = true;
            next = i;
            const unsigned id = runId;
            if (!TestOut().empty()) DiagLog("inenc start seg" + std::to_string(i));
            std::thread([this, jb, ep, id, i, e, dir]() mutable {
                Cutter c(*this, id, i, e);
                inproc::Enc enc;
                enc.out = [&c](const uint8_t* b, size_t n) { return c.Feed(b, n); };
                bool encOk = false, joined = false;
                double tOpen = 0;
                const bool failTest = !TestOut().empty() && GetEnvironmentVariableW(L"MOVPLAY_INENC_FAIL", nullptr, 0);   // 試験用: 開けなかったときに戻れるか
                std::thread opener([&] { const double t = inproc::NowMs(); encOk = !failTest && enc.Open(dir, ep); tOpen = inproc::NowMs() - t; });
                enc.cancelled = [this, id] { return runId != id; };
                jb.sink = [&](AVBufferRef* b) {
                    if (!joined) { opener.join(); joined = true; }
                    if (!encOk) { inproc::Av().av_buffer_unref(&b); return false; }
                    return enc.Push(b);
                };
                inproc::Stats st;
                const ULONGLONG t0 = GetTickCount64();
                const int r = inproc::Produce(dir, jb, nullptr, [this, id] { return runId != id; }, st);
                if (!joined) { opener.join(); joined = true; }
                const bool ok = r == 0 && encOk && enc.Finish();
                if (ok) c.Last();
                if (!TestOut().empty())
                    DiagLog("inenc result=" + std::to_string(r) + " enc=" + std::to_string(encOk) + " ok=" + std::to_string(ok) + " frames=" + std::to_string(st.frames) +
                            " reused=" + std::to_string(st.reused) + " fused=" + std::to_string(st.fused) + " why=" + st.why + " ms=" + std::to_string(GetTickCount64() - t0) +
                            " open=" + std::to_string((int)tOpen) + " first=" + std::to_string((int)st.tFirst) + " f30=" + std::to_string((int)st.t30));
                std::lock_guard<std::mutex> lk(m);
                if (id == runId) {
                    alive = false;
                    if (!c.produced && !c.cancelled) {
                        if (encOk && r == 1) inprocOff = true;   // 合成ができなかった → 今の方式
                        inencOff = true;                         // 中での圧縮をやめて ffmpeg で（同じ圧縮方式から）
                        Start(i, e);
                    }
                    cv.notify_all();
                }
            }).detach();
            return;
        }
        vector<wstring> args;
        if (useInproc) {
            // 映像は Matroska に包んだ生の 4:2:0。時刻は -r で元の速さの一定間隔にする（今の方式と同じ時刻）
            args = { L"-hide_banner", L"-loglevel", L"error", L"-y",
                     L"-r", wstring(j.i.rate.begin(), j.i.rate.end()), L"-probesize", L"32", L"-analyzeduration", L"0", L"-f", L"matroska", L"-i", L"pipe:0" };   // 中身は見出しに全部書いてあるので、調べるために何コマも待たない   // 「-」は ffmpeg 8 では fd: になり、同梱版には無い
            if (j.i.audio) {
                if (i) Add(args, { L"-ss", ss });   // 音は元の動画から、今と同じ位置で
                Add(args, { L"-i", j.src, L"-map", L"0:v:0", L"-map", L"1:a:0", L"-c:a", L"aac", L"-b:a", L"160k", L"-ac", L"2", L"-ar", L"48000" });
            } else Add(args, { L"-map", L"0:v:0" });
            Add(args, encs[e]);
            Add(args, { L"-sn", L"-dn", L"-map_metadata", L"-1", L"-map_chapters", L"-1", L"-metadata", L"title=" + j.base,
                        L"-color_primaries", j.prim, L"-color_trc", j.trc, L"-colorspace", L"bt709", L"-color_range", L"tv" });
        } else {
            // 頭からのときは -ss を付けない（先頭の時刻が 0 でない FLV などで、-ss 0 だと 1 コマも出ないことがある）
            args = ConvertArgs(j, i == 0 ? vector<wstring>{} : vector<wstring>{ L"-ss", ss }, {}, encs[e]);
        }
        // NVIDIA: GPU の準備（CUDA）を最初のコマが届く前に始めさせる。エンコーダーはこの GPU をそのまま使う（出力は同じ）
        if (encs[e][1] == L"h264_nvenc") args.insert(args.begin() + 1, { L"-init_hw_device", L"cuda=cu:0" });
        if (!keys.empty()) Add(args, { L"-force_key_frames", keys });
        Add(args, { L"-output_ts_offset", ss, L"-muxdelay", L"0", L"-muxpreload", L"0", L"-f", L"mpegts", L"-" });
        if (!TestOut().empty()) {
            DiagLog("cpu=" + std::to_string(CpuBudget()) + " encoder=" + ToUtf8(encs[e][1]) + " option=" + ToUtf8(encs[e][2]));
            wstring all;   // 試験のときだけ、ffmpeg に渡す引数を全部残す（工程ごとの時間を測るため）
            for (auto& x : args) all += L"\x1F" + x;
            DiagLog("args=" + ToUtf8(all));
        }
        HANDLE rd = nullptr, inW = nullptr;
        const double tSpawn0 = inproc::NowMs();
        HANDLE p = Spawn(j.s.ffmpeg, args, &rd, 1u << 20, useInproc ? &inW : nullptr);
        if (!p) { Start(i, e + 1); return; }
        if (!TestOut().empty()) DiagLog("spawn ms=" + std::to_string((int)(inproc::NowMs() - tSpawn0)));
        proc = p;
        alive = true;
        runInenc = false;
        next = i;
        const unsigned id = runId;
        if (useInproc) {
            inproc::Job jb;
            jb.src = ToUtf8(j.src); jb.bg = ToUtf8(j.bgChain); jb.fg = ToUtf8(j.fgChain); jb.tail = ToUtf8(j.tailChain);
            jb.tw = j.tw; jb.th = j.th; jb.ss = starts[i]; jb.seek = i > 0;
            jb.threads = CpuBudget() <= 4 ? (int)CpuBudget() : 0;   // ffmpeg の -threads と同じ
            const wstring dir = j.s.ffmpeg.substr(0, j.s.ffmpeg.find_last_of(L'\\') + 1);
            std::thread([this, jb, id, inW, dir, tSpawn0] {
                const double tp0 = inproc::NowMs();
                inproc::Stats st;
                const ULONGLONG t0 = GetTickCount64();
                const int r = inproc::Produce(dir, jb, inW, [this, id] { return runId != id; }, st);
                if (r == 1) inprocFailed = id;   // 標準入力を閉じる前に印を付ける（ffmpeg はそのあとで終わる）
                CloseHandle(inW);
                inprocDone = id;
                if (!TestOut().empty())
                    DiagLog("inproc result=" + std::to_string(r) + " frames=" + std::to_string(st.frames) + " reused=" + std::to_string(st.reused) +
                            " fused=" + std::to_string(st.fused) + " why=" + st.why + " ms=" + std::to_string(GetTickCount64() - t0) +
                            " load=" + std::to_string((int)st.tLoad) + " open=" + std::to_string((int)st.tOpen) + " dec=" + std::to_string((int)st.tDec) + " fg=" + std::to_string((int)st.tFg) + " bg=" + std::to_string((int)st.tBg) + " fuse=" + std::to_string((int)st.tFuse) + " comp=" + std::to_string((int)st.tComp) + " first=" + std::to_string((int)st.tFirst) + " f30=" + std::to_string((int)st.t30) +
                            " spawn->produce=" + std::to_string((int)(tp0 - tSpawn0)));
            }).detach();
        }
        std::thread(&Streamer::Read, this, id, i, e, p, rd, useInproc).detach();
    }

    // MPEG-TS（188 バイトずつ）を受け取り、区間の頭のキーフレームが来たら切る（ffmpeg の出力でも、中で作った出力でも同じ）
    struct Cutter {
        Streamer& s;
        const unsigned id;
        const int e, from;
        int k, pmt = -1;
        vector<BYTE> cur, pending, psi;   // psi = 番組表（PAT/PMT）。各区間の頭に必要
        bool produced = false, cancelled = false, firstByte = false;
        const double tol, tr0;
        BYTE part[188];
        size_t carry = 0;
        Cutter(Streamer& st, unsigned i, int from, int enc) : s(st), id(i), e(enc), from(from), k(from), tol(0.5 / st.j.fps), tr0(inproc::NowMs()) {}
        bool finish(vector<BYTE>& d, bool wait) {   // 区間 k ができた。先回りしすぎていたら待つ
            std::unique_lock<std::mutex> lk(s.m);
            if (id != s.runId) return false;
            if (!TestOut().empty() && k <= from + 2)
                DiagLog("seg" + std::to_string(k) + " done ms=" + std::to_string((int)(inproc::NowMs() - tr0)));
            auto sg = std::make_shared<Segment>();
            sg->ok = true;
            sg->data.swap(d);
            s.segs[k] = sg;
            s.next = k + 1;
            produced = true;
            s.enc = e;   // 使えた方式を覚えて、次からはそれを使う
            s.cv.notify_all();
            if (wait) s.cv.wait(lk, [&] { return id != s.runId || s.next <= s.want + 4; });
            return id == s.runId;
        }
        void Packet(const BYTE* t) {
            const int pid = ((t[1] & 0x1F) << 8) | t[2];
            const bool start = (t[1] & 0x40) != 0, hasAf = (t[3] & 0x20) != 0, hasPayload = (t[3] & 0x10) != 0;
            const int off = hasAf ? 5 + t[4] : 4;
            if (pid == 0 || pid == pmt || pid == 0x11) {   // 番組表は次の映像の前にまとめて置く
                if (pid == 0 && start && off + 13 < 188) { const BYTE* q = t + off + 1 + t[off]; if (q + 12 <= t + 188) pmt = ((q[10] & 0x1F) << 8) | q[11]; }
                pending.insert(pending.end(), t, t + 188);
                return;
            }
            // 映像の頭で、中身がキーフレーム（H.264 の SPS か IDR）なら区間の切れ目の候補
            if (start && hasPayload && off + 14 <= 188 && t[off] == 0 && t[off + 1] == 0 && t[off + 2] == 1 && (t[off + 3] & 0xF0) == 0xE0 && (t[off + 7] & 0x80)) {
                const BYTE* q = t + off + 9;
                const long long pts = ((long long)(q[0] & 0x0E) << 29) | (q[1] << 22) | ((q[2] & 0xFE) << 14) | (q[3] << 7) | (q[4] >> 1);
                bool key = false;
                for (int x = off + 9 + t[off + 8]; x + 3 < 188 && !key; x++)
                    key = t[x] == 0 && t[x + 1] == 0 && t[x + 2] == 1 && ((t[x + 3] & 0x1F) == 7 || (t[x + 3] & 0x1F) == 5);
                if (key && k + 1 < s.Count() && !cur.empty() && pts / 90000.0 >= s.starts[k + 1] - tol) {
                    if (!finish(cur, true)) { cancelled = true; return; }
                    cur.clear();
                    k++;
                    if (pending.empty()) cur = psi;
                }
            }
            if (psi.empty() && !pending.empty()) psi = pending;
            if (!pending.empty()) { cur.insert(cur.end(), pending.begin(), pending.end()); pending.clear(); }
            cur.insert(cur.end(), t, t + 188);
        }
        bool Feed(const BYTE* p, size_t n) {
            if (!firstByte && n && !TestOut().empty()) { firstByte = true; DiagLog("first ts bytes ms=" + std::to_string((int)(inproc::NowMs() - tr0))); }
            if (carry && !cancelled) {   // 前の続き（188 バイトの途中で切れていた分）
                const size_t c = (std::min)(188 - carry, n);
                memcpy(part + carry, p, c); carry += c; p += c; n -= c;
                if (carry < 188) return true;
                carry = 0;
                Packet(part);
            }
            for (; n >= 188 && !cancelled; p += 188, n -= 188) Packet(p);
            if (n && !cancelled) { memcpy(part, p, n); carry = n; }
            return !cancelled;
        }
        void Last() {   // 最後まで出た。残りを最後の区間にする
            if (cancelled || cur.empty() || k >= s.Count()) return;
            cur.insert(cur.end(), pending.begin(), pending.end());
            finish(cur, false);
        }
    };

    // ffmpeg の出力を読む
    void Read(unsigned id, int from, int e, HANDLE p, HANDLE rd, bool viaInproc) {
        Cutter c(*this, id, from, e);
        vector<BYTE> buf(65536);
        DWORD got = 0;
        while (!c.cancelled && ReadFile(rd, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) c.Feed(buf.data(), got);
        CloseHandle(rd);
        WaitForSingleObject(p, c.cancelled ? 2000 : INFINITE);
        // 中で合成していたときは、その結果（失敗の印）が出るのを待ってから次を決める（ffmpeg が先に終わることがある）
        for (int w = 0; viaInproc && inprocDone != id && w < 1000; w++) Sleep(5);
        DWORD code = 1;
        GetExitCodeProcess(p, &code);
        if (code == 0) c.Last();
        {
            std::lock_guard<std::mutex> lk(m);
            if (id == runId) {
                alive = false;
                proc = nullptr;
                if (!c.produced && !c.cancelled) {
                    if (inprocFailed == id) { inprocOff = true; Start(from, e); }   // 中での合成ができなかった。今の方式で同じ圧縮方式から
                    else Start(from, e + 1);   // この方式では変換できなかった。次の方式で
                }
                cv.notify_all();
            }
        }
        CloseHandle(p);
    }
};

static bool SendAll(SOCKET c, const char* p, size_t n) {
    while (n) {
        int r = send(c, p, (int)(std::min)(n, (size_t)1 << 20), 0);
        if (r <= 0) return false;
        p += r; n -= r;
    }
    return true;
}
void Streamer::Serve(SOCKET c, const string& req) {
    last = GetTickCount64();
    const string line = req.substr(0, req.find("\r\n"));
    const size_t a = line.find(' '), b = line.find(' ', a + 1);
    const string method = line.substr(0, a), path = a == string::npos ? "" : line.substr(a + 1, b - a - 1);
    const string prefix = "/" + token + "/";
    const char* type = nullptr;
    std::shared_ptr<const Segment> segment;
    vector<BYTE> manifest;
    // 合言葉（token）の下で「seg数字.ts」なら区間、それ以外は全部目次を返す。
    // 名前の部分は比べない: プレーヤーが括弧などの % 書きを戻したり付け直したりしても、どんな記号の名前でも開ける（比べる手間もない）
    size_t q = path.find('?');
    const string rest = path.rfind(prefix, 0) == 0 ? path.substr(prefix.size(), q == string::npos ? string::npos : q - prefix.size()) : string();
    size_t d = 3;
    while (d < rest.size() && rest[d] >= '0' && rest[d] <= '9') d++;
    const bool isSeg = rest.size() > 6 && rest.compare(0, 3, "seg") == 0 && d > 3 && d + 3 == rest.size() && rest.compare(d, 3, ".ts") == 0;
    if (path.rfind(prefix, 0) == 0 && !isSeg) {
        type = "application/vnd.apple.mpegurl";
        manifest.assign(playlist.begin(), playlist.end());
        std::thread([this] { Begin(true); }).detach();   // 目次を読みに来たら、区間を頼まれる前に変換を始めておく
    } else if (isSeg) {
        const int i = atoi(rest.c_str() + 3);
        Begin(false);
        if (i >= 0 && i < Count() && Get(i, segment)) type = "video/mp2t";
    }

    const auto& data = segment ? segment->data : manifest;
    char head[512];
    size_t from = 0, to = data.empty() ? 0 : data.size() - 1;
    if (!type) sprintf_s(head, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    else {
        // Range（一部分だけ）の要求に答える
        string lower = req;
        for (auto& ch : lower) ch = (char)tolower((unsigned char)ch);
        const size_t rp = lower.find("\r\nrange: bytes=");
        unsigned long long x = 0, y = 0;
        const int got = rp == string::npos || data.empty() ? 0 : sscanf_s(lower.c_str() + rp + 15, "%llu-%llu", &x, &y);
        const bool partial = got >= 1 && x < data.size();
        if (partial) {
            from = (size_t)x;
            if (got == 2 && y >= x) to = (std::min)((size_t)y, data.size() - 1);
        }
        int n = sprintf_s(head, "HTTP/1.1 %s\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n",
                          partial ? "206 Partial Content" : "200 OK", type, data.empty() ? 0 : to - from + 1);
        if (partial) n += sprintf_s(head + n, sizeof(head) - n, "Content-Range: bytes %zu-%zu/%zu\r\n", from, to, data.size());
        sprintf_s(head + n, sizeof(head) - n, "Connection: close\r\n\r\n");
    }
    DiagLog(ToUtf8(j.base) + " " + line + " -> " + (type ? std::to_string(data.size()) : string("404")));
    if (SendAll(c, head, strlen(head)) && type && method != "HEAD" && !data.empty())
        SendAll(c, (const char*)data.data() + from, to - from + 1);
    shutdown(c, SD_SEND);
    closesocket(c);
    last = GetTickCount64();
}

static bool PlayerRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;
    PROCESSENTRY32W pe = { sizeof(pe) };
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = _wcsicmp(pe.szExeFile, L"Microsoft.Media.Player.exe") == 0;
    CloseHandle(snap);
    return found;
}

// ===== 予備: 変換を最後まで済ませてキャッシュに置く（流し込みの許可が無いとき）=====
// 変換できたら out に置き場所を入れて true。できなければ知らせて false
static bool ConvertCached(Job& j, const WIN32_FILE_ATTRIBUTE_DATA& fa, wstring& out) {
    const wstring cache = AppDir() + L"\\cache";
    SHCreateDirectoryExW(nullptr, cache.c_str(), nullptr);
    CleanCache(cache);
    wchar_t key[64];
    swprintf_s(key, L"|%llu|%llu", ((ULONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, FileTimeU(fa.ftLastWriteTime));
    // 同じ動画（場所・大きさ・更新日時が同じ）なら前の変換結果を使う
    ULONGLONG h = 1469598103934665603ULL;   // FNV-1a
    for (wchar_t c : wstring(kCacheVer) + L"|" + Lower(j.src) + key) {
        h = (h ^ (BYTE)(c & 0xFF)) * 1099511628211ULL;
        h = (h ^ (BYTE)(c >> 8)) * 1099511628211ULL;
    }
    wchar_t hash[32];
    swprintf_s(hash, L"%016llx", h);
    const wstring outDir = cache + L"\\" + wstring(hash).substr(0, 10);
    out = outDir + L"\\" + j.base + L".mp4";
    if (!Exists(out)) {
        CreateDirectoryW(outDir.c_str(), nullptr);
        if (j.vf.empty()) Prepare(j);
        const wstring tmp = out + L"." + std::to_wstring(GetCurrentProcessId()) + L".part.mp4";
        bool ok = false;
        for (auto& enc : Encoders()) {
            vector<wstring> args = ConvertArgs(j, {}, {}, enc);
            Add(args, { L"-movflags", L"+faststart", tmp });
            if ((ok = Run(j.s.ffmpeg, args) == 0 && Exists(tmp))) break;
            DeleteFileW(tmp.c_str());
        }
        if (!ok || !MoveFileExW(tmp.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmp.c_str());
            RemoveDirectoryW(outDir.c_str());
            ShowMessage(L"「" + j.name + L"」を再生用に変換できませんでした。\n動画が壊れているか、対応していない形式の可能性があります。");
            return false;
        }
    } else Touch(outDir);
    WaitUntilFree(out);
    return true;
}

// ===== まとめ役（ハブ） =====
// 動画を開くたびに MovPlay.exe が起動するが、配信と変換は最初に起動した 1 つ（ハブ）がまとめて受け持つ。
// あとから起動した MovPlay.exe は、動画の場所をハブに渡してすぐ終わる（エクスプローラーで 100 本選んで開いても軽い）。
// ハブは届いた動画を名前順にまとめて 1 回でメディア プレーヤーに渡す（純正で読めるものは元のファイルのまま）。
// メディア プレーヤーが閉じられたら終わる。配信するものが無ければ渡した時点で終わる（常駐しない）。
static const wchar_t* kHubMutex = L"Local\\MovPlay.Hub";
static const wchar_t* kHubPipe = L"\\\\.\\pipe\\MovPlay.Hub";

// メディア プレーヤーに渡す。verb は Play（いま再生。複数なら全部をキューに入れる）か Enqueue（再生キューに足す）。
// open は 1 本しか受け取らないので使わない（純正の AppxManifest の複数選択対応は Play と Enqueue だけ）
static void ActivateMany(const vector<wstring>& files, const wchar_t* verb) {
    if (files.empty()) return;
    if (!TestOut().empty()) {
        wstring t = wcscmp(verb, L"Enqueue") == 0 ? L"ENQUEUE:" : L"OPEN:";
        for (size_t i = 0; i < files.size(); i++) t += (i ? L"\n" : L"") + files[i];
        WriteUtf8File(TestOut(), ToUtf8(t));
        return;
    }
    vector<PIDLIST_ABSOLUTE> ids;
    for (auto& f : files) {
        PIDLIST_ABSOLUTE id = nullptr;
        if (SUCCEEDED(SHParseDisplayName(f.c_str(), nullptr, &id, 0, nullptr))) ids.push_back(id);
    }
    IShellItemArray* arr = nullptr;
    IApplicationActivationManager* aam = nullptr;
    if (!ids.empty() &&
        SUCCEEDED(SHCreateShellItemArrayFromIDLists((UINT)ids.size(), (PCIDLIST_ABSOLUTE_ARRAY)ids.data(), &arr)) &&
        SUCCEEDED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&aam)))) {
        DWORD pid = 0;
        aam->ActivateForFile(kAumid, arr, verb, &pid);
    }
    if (aam) aam->Release();
    if (arr) arr->Release();
    for (auto id : ids) CoTaskMemFree(id);
}

// あとから起動した MovPlay.exe: ハブに動画の場所を渡す。受け取ってもらえたら true
static bool SendToHub(const wstring& path) {
    HANDLE h = CreateFileW(kHubPipe, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(kHubPipe, 1000);
        return false;
    }
    const DWORD len = (DWORD)(path.size() * sizeof(wchar_t));
    DWORD w = 0, r = 0;
    BYTE ack = 0;
    const bool ok = WriteFile(h, &len, sizeof(len), &w, nullptr) && WriteFile(h, path.data(), len, &w, nullptr) &&
                    ReadFile(h, &ack, 1, &r, nullptr) && r == 1 && ack == 1;
    CloseHandle(h);
    return ok;
}

class Hub {
public:
    explicit Hub(HANDLE mutex) : mutex(mutex) {}
    void Run(const wstring& first);   // 戻らない

private:
    HANDLE mutex;
    std::mutex qm;
    std::condition_variable qcv;
    std::deque<wstring> queue;
    bool closing = false;
    std::mutex sm;
    std::map<string, std::shared_ptr<Streamer>> streams;
    int port = 0;
    wstring dir;   // %TEMP%\MovPlay（メディア プレーヤーに渡す小さなプレイリストの置き場所）

    void Push(const wstring& p) { std::lock_guard<std::mutex> lk(qm); queue.push_back(p); qcv.notify_all(); }
    void PipeLoop();
    void Connection(SOCKET c);
    void Batch(vector<wstring> files, const wchar_t* verb, const wstring& early, const Info& info);
    std::shared_ptr<Streamer> MakeStream(Job& j);
    void Cleanup();
};

void Hub::PipeLoop() {
    for (;;) {
        HANDLE p = CreateNamedPipeW(kHubPipe, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    PIPE_UNLIMITED_INSTANCES, 4096, 65536, 0, nullptr);
        if (p == INVALID_HANDLE_VALUE) { Sleep(100); continue; }
        if (ConnectNamedPipe(p, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            DWORD len = 0, r = 0;
            if (ReadFile(p, &len, sizeof(len), &r, nullptr) && r == sizeof(len) && len > 0 && len < 65536 && len % 2 == 0) {
                wstring path(len / 2, L'\0');
                DWORD got = 0;
                while (got < len && ReadFile(p, (BYTE*)&path[0] + got, len - got, &r, nullptr) && r) got += r;
                BYTE ack = 0;
                if (got == len) {
                    std::lock_guard<std::mutex> lk(qm);
                    if (!closing) { queue.push_back(path); qcv.notify_all(); ack = 1; }
                }
                DWORD w = 0;
                WriteFile(p, &ack, 1, &w, nullptr);
                FlushFileBuffers(p);
            }
        }
        DisconnectNamedPipe(p);
        CloseHandle(p);
    }
}

void Hub::Connection(SOCKET c) {
    DWORD timeout = 30000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == string::npos && req.size() < 32768) {
        int r = recv(c, buf, sizeof(buf), 0);
        if (r <= 0) { closesocket(c); return; }
        req.append(buf, r);
    }
    // 1 行目の "GET /<token>/..." から、どの動画の要求かを見分ける
    const size_t a = req.find(" /"), b = a == string::npos ? string::npos : req.find('/', a + 2);
    std::shared_ptr<Streamer> st;
    if (b != string::npos) {
        std::lock_guard<std::mutex> lk(sm);
        auto it = streams.find(req.substr(a + 2, b - a - 2));
        if (it != streams.end()) st = it->second;
    }
    if (st) { st->Serve(c, req); return; }
    static const char nf[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    SendAll(c, nf, sizeof(nf) - 1);
    shutdown(c, SD_SEND);
    closesocket(c);
}

std::shared_ptr<Streamer> Hub::MakeStream(Job& j) {
    // 透過（平面の透過）で NVIDIA なら、GPU の準備（約 0.1〜0.3 秒）を今から始めておく（中での圧縮で使う。1 回だけ）
    if (j.i.pix.rfind("yuva", 0) == 0 && !j.i.audio && !Encoders().empty() && Encoders()[0][1] == L"h264_nvenc") {
        const wstring dir = j.s.ffmpeg.substr(0, j.s.ffmpeg.find_last_of(L'\\') + 1);
        std::thread([dir] {
            const double t = inproc::NowMs();
            inproc::Cuda(dir);
            if (!TestOut().empty()) DiagLog("cuda ready ms=" + std::to_string((int)(inproc::NowMs() - t)));
        }).detach();
    }
    auto st = std::make_shared<Streamer>();
    st->j = j;
    st->j.fps = (std::min)(j.i.fps, (double)kMaxFps);   // 区間の長さを決めるのに使う（Prepare と同じ値）
    unsigned int r1 = 0, r2 = 0;
    rand_s(&r1); rand_s(&r2);
    char tok[32];
    sprintf_s(tok, "%08x%08x", r1, r2);
    st->token = tok;
    st->Setup();
    // 動画ごとにフォルダーを分ける（同じ名前の動画を続けて開いても混ざらない。題名はファイル名で付く）
    st->folder = dir + L"\\" + wstring(tok, tok + 8);
    SHCreateDirectoryExW(nullptr, st->folder.c_str(), nullptr);
    // アドレスの最後を動画の名前にする（UTF-8 を % で書く。英数字と一部の記号はそのまま）
    string name;
    for (unsigned char ch : ToUtf8(j.base)) {
        if ((ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'z') || (ch && strchr("-_.~()!'*,;=@$&+", ch))) name += (char)ch;   // 区切りに使わない記号はそのまま（括弧を % にすると題名が崩れる）
        else { char h[4]; sprintf_s(h, "%%%02X", ch); name += h; }
    }
    if (name.empty() || (name.size() > 6 && name.compare(0, 3, "seg") == 0 && name.compare(name.size() - 3, 3, ".ts") == 0)) name += "_video";   // 区間の名前と被らないように
    st->listName = name;
    char head[96];
    sprintf_s(head, "http://127.0.0.1:%d/%s/", port, tok);
    const string url = head + name;
    // 中に日本語の題名を書くとメディア プレーヤーが読み込めないことがあるので、中身は英数字だけにする
    st->m3u = st->folder + L"\\" + j.base + L".m3u";
    if (!WriteUtf8File(st->m3u, "#EXTM3U\r\n#EXTINF:-1,\r\n" + string(url) + "\r\n")) return nullptr;
    // 配信している間は開いたままにして、ほかの MovPlay に片付けられないようにする（読むのは自由）
    st->hold = CreateFileW(st->m3u.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::lock_guard<std::mutex> lk(sm);
    streams[st->token] = st;
    return st;
}

void Hub::Batch(vector<wstring> files, const wchar_t* verb, const wstring& early, const Info& info) {
    // エクスプローラーと同じ名前順に並べる（届く順はばらばらなので）
    std::sort(files.begin(), files.end(), [](const wstring& x, const wstring& y) { return StrCmpLogicalW(x.c_str(), y.c_str()) < 0; });
    files.erase(std::unique(files.begin(), files.end(), [](const wstring& x, const wstring& y) { return _wcsicmp(x.c_str(), y.c_str()) == 0; }), files.end());
    const Settings s = LoadSettings();
    const bool haveFfmpeg = Exists(s.ffmpeg) && Exists(s.ffprobe);
    const bool stream = Flag(L"Stream");
    const size_t n = files.size();
    vector<wstring> items(n);
    vector<Job> jobs(n);
    vector<char> convert(n, 0);
    // 動画の情報を調べる（多いときは 8 本ずつ同時に）
    std::atomic<size_t> nextIndex{ 0 };
    auto worker = [&] {
        for (size_t i; (i = nextIndex++) < n;) {
            Job& j = jobs[i];
            j.src = files[i];
            j.name = PathFindFileNameW(j.src.c_str());
            {   // 長いパスを短い名前（8.3 形式）で受け取ったときも、題名は元の長い名前にする
                wstring lp = j.src.size() >= MAX_PATH && j.src.compare(0, 2, L"\\\\") != 0 ? L"\\\\?\\" + j.src : j.src;
                wchar_t ln[MAX_PATH * 4] = {};
                const DWORD got = GetLongPathNameW(lp.c_str(), ln, MAX_PATH * 4);
                if (got && got < MAX_PATH * 4) j.name = PathFindFileNameW(ln);
            }
            const wstring ext = Lower(PathFindExtensionW(j.src.c_str()));
            j.base = j.name.substr(0, j.name.size() - ext.size());
            j.s = s;
            items[i] = j.src;
            if (!haveFfmpeg) continue;
            j.i = j.src == early ? info : Probe(s, j.src);
            // 映像が無い（音楽など）・純正で再生できるものは、元のファイルのまま
            if (j.i.hasVideo && !IsNative(j.i, ext)) convert[i] = 1;
        }
    };
    vector<std::thread> ts;
    const size_t workers=(std::min)(n,(size_t)(std::min)(8u,CpuBudget()));
    for (size_t t=1; t<workers; ++t) ts.emplace_back(worker);
    worker();
    for (auto& t : ts) t.join();

    std::shared_ptr<Streamer> head;   // 最初に再生される配信は、メディア プレーヤーの起動と同時に変換を始める
    for (size_t i = 0; i < n; i++) {
        if (!convert[i]) continue;
        if (stream && port && jobs[i].i.duration > 0.2) {   // 配信の受付が無いときは流し込みを使わない（予備へ）
            if (auto st = MakeStream(jobs[i])) {
                items[i] = st->m3u;
                if (!head) head = st;
                continue;
            }
        }
        // 流し込みが使えないときは、変換を済ませてから開く（予備）
        WIN32_FILE_ATTRIBUTE_DATA fa;
        wstring out;
        if (GetFileAttributesExW(jobs[i].src.c_str(), GetFileExInfoStandard, &fa) && ConvertCached(jobs[i], fa, out)) items[i] = out;
        else items[i].clear();
    }
    items.erase(std::remove(items.begin(), items.end(), wstring()), items.end());
    if (head && wcscmp(verb, L"Play") == 0) std::thread([head] { head->Begin(true); }).detach();
    ActivateMany(items, verb);
}

void Hub::Cleanup() {
    std::lock_guard<std::mutex> lk(sm);
    for (auto& kv : streams) {
        auto& st = kv.second;
        st->Stop();
        if (st->hold != INVALID_HANDLE_VALUE) CloseHandle(st->hold);
        DeleteFileW(st->m3u.c_str());
        RemoveDirectoryW(st->folder.c_str());
    }
}

void Hub::Run(const wstring& first) {
    std::thread(&Hub::PipeLoop, this).detach();   // 先に受付を始める（あとから起動した MovPlay を待たせない）
    Push(first);
    if (Flag(L"RedirectOpen")) ApplyRedirect();
    HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, L"Local\\MovPlay.Stream.Quit");   // アンインストールのときに全部止める合図
    if (quit) ResetEvent(quit);

    wchar_t tmpDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tmpDir);
    dir = wstring(tmpDir) + L"MovPlay";
    // 前の残り（使用中＝配信中のものは消せないので残る）を片付ける
    ForEachEntry(dir, [&](const WIN32_FIND_DATAW& fd) {
        const wstring p = dir + L"\\" + fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { DeleteFileW(p.c_str()); return; }
        ForEachEntry(p, [&](const WIN32_FIND_DATAW& f2) { DeleteFileW((p + L"\\" + f2.cFileName).c_str()); });
        RemoveDirectoryW(p.c_str());
    });
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);

    // 配信の受付（この PC の中だけ。ポートは空いている所を自動で）
    WSADATA wsa;
    SOCKET ls = INVALID_SOCKET;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int alen = sizeof(addr);
        if (ls != INVALID_SOCKET && bind(ls, (sockaddr*)&addr, sizeof(addr)) == 0 && listen(ls, 64) == 0 && getsockname(ls, (sockaddr*)&addr, &alen) == 0) {
            port = ntohs(addr.sin_port);
            std::thread([this, ls] {
                for (SOCKET c; (c = accept(ls, nullptr, nullptr)) != INVALID_SOCKET;)
                    std::thread([this, c] { Connection(c); }).detach();
            }).detach();
        } else if (ls != INVALID_SOCKET) { closesocket(ls); ls = INVALID_SOCKET; }
    }

    const bool test = !TestOut().empty();
    ULONGLONG lastBatch = 0;
    for (;;) {
        vector<wstring> files;
        wstring early;
        Info info;
        {
            std::unique_lock<std::mutex> lk(qm);
            qcv.wait_for(lk, std::chrono::seconds(2), [&] { return !queue.empty(); });
            if (!queue.empty()) {
                // Probe during the multi-select window. Never block the pipe receiving later paths.
                const auto start=std::chrono::steady_clock::now();
                const wstring candidate=queue.front();
                lk.unlock();
                const auto settings=LoadSettings();
                if (Exists(settings.ffprobe) && Exists(settings.ffmpeg)) {
                    // 透過の素材によくある形式で NVIDIA なら、調べている間に GPU の準備を始めておく（中での圧縮で使う。1 回だけ）
                    const wstring ext = Lower(PathFindExtensionW(candidate.c_str()));
                    if ((ext == L".mov" || ext == L".mxf" || ext == L".mkv") && !Encoders().empty() && Encoders()[0][1] == L"h264_nvenc") {
                        const wstring fdir = settings.ffmpeg.substr(0, settings.ffmpeg.find_last_of(L'\\') + 1);
                        std::thread([fdir] {
                            const double t = inproc::NowMs();
                            inproc::Cuda(fdir);
                            if (!TestOut().empty()) DiagLog("cuda ready (early) ms=" + std::to_string((int)(inproc::NowMs() - t)));
                        }).detach();
                    }
                    early=candidate;
                    info=Probe(settings,candidate);
                    if (!TestOut().empty()) DiagLog("probe done");
                }
                lk.lock();
                if (queue.size()==1)
                    qcv.wait_until(lk,start+std::chrono::milliseconds(65),[&]{return queue.size()>1;});
                if (queue.size()>1) {
                    const auto deadline=start+std::chrono::seconds(4);
                    while (std::chrono::steady_clock::now()<deadline) {
                        const size_t seen=queue.size();
                        if (!qcv.wait_for(lk,std::chrono::milliseconds(120),[&]{return queue.size()!=seen;})) break;
                    }
                }
                files.assign(queue.begin(), queue.end());
                queue.clear();
            }
        }
        const ULONGLONG now = GetTickCount64();
        if (!files.empty()) {
            // 直前に渡したばかりなら（同じ選択の続き）再生キューに足す。そうでなければ普通に開く
            Batch(std::move(files), port && lastBatch && now - lastBatch < 3000 ? L"Enqueue" : L"Play", early, info);
            lastBatch = GetTickCount64();
        }
        if (quit && WaitForSingleObject(quit, 0) == WAIT_OBJECT_0) break;
        // しばらく使われていない動画は ffmpeg を止め、作った区間も手放す（100 本並べても軽く）
        const ULONGLONG now2 = GetTickCount64();
        size_t count = 0;
        ULONGLONG newest = 0;
        {
            std::lock_guard<std::mutex> lk(sm);
            count = streams.size();
            for (auto& kv : streams) {
                const ULONGLONG l = kv.second->last.load();
                newest = (std::max)(newest, l);
                if (now2 > l + 15000) kv.second->Drop();
            }
        }
        {
            std::lock_guard<std::mutex> lk(qm);
            if (!queue.empty()) continue;
        }
        // 配信するものが無い（純正で読める動画だけだった）ときも、同じ選択の続きが届く 3 秒は待つ
        const bool done = count == 0 ? now2 > lastBatch + 3000
                        : test ? now2 > (std::max)(newest, lastBatch) + 20000 : now2 > lastBatch + 30000 && !PlayerRunning();
        if (!done) continue;
        // 終わると決めたのと同じロックの中で受付を締め切る（その間に届いた動画を配信にしてすぐ消す、を起こさない）
        bool late = false;
        {
            std::lock_guard<std::mutex> lk(qm);
            late = !queue.empty();
            if (!late) closing = true;
        }
        if (!late) break;
    }
    // 終わる: 受付を締め切り（終了合図で抜けた場合も）、あとから起動した MovPlay が自分でハブになれるようにする
    { std::lock_guard<std::mutex> lk(qm); closing = true; }
    CloseHandle(mutex);
    if (ls != INVALID_SOCKET) closesocket(ls);
    Cleanup();
    ExitProcess(0);
}

// 元の場所にないファイルを、同じ名前で Windows の検索の索引（Windows Search）から探す。
// 索引に SQL で問い合わせる（search-ms は検索が終わる前に空を返すため使わない）。
// 見つかったら、元の場所と最も近い場所（前方一致の長さ）、同じなら新しいものを返す。見つからなければ空
static wstring FindMoved(const wstring& full) {
    const wstring name = PathFindFileNameW(full.c_str());
    if (name.empty()) return L"";
    wstring quoted;
    for (wchar_t ch : name) { quoted += ch; if (ch == L'\'') quoted += L'\''; }
    const wstring sql = L"SELECT TOP 200 System.ItemUrl FROM SYSTEMINDEX WHERE System.FileName = '" + quoted + L"'";
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    vector<wstring> hits;
    IDataInitialize* di = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_MSDAINITIALIZE, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&di)))) {
        IDBInitialize* dbi = nullptr;
        wchar_t conn[] = L"Provider=Search.CollatorDSO;Extended Properties='Application=Windows';";
        if (SUCCEEDED(di->GetDataSource(nullptr, CLSCTX_INPROC_SERVER, conn, IID_IDBInitialize, (IUnknown**)&dbi)) &&
            SUCCEEDED(dbi->Initialize())) {
            IDBCreateSession* cs = nullptr;
            IDBCreateCommand* cc = nullptr;
            ICommandText* ct = nullptr;
            IRowset* rs = nullptr;
            if (SUCCEEDED(dbi->QueryInterface(IID_PPV_ARGS(&cs))) &&
                SUCCEEDED(cs->CreateSession(nullptr, IID_IDBCreateCommand, (IUnknown**)&cc)) &&
                SUCCEEDED(cc->CreateCommand(nullptr, IID_ICommandText, (IUnknown**)&ct)) &&
                SUCCEEDED(ct->SetCommandText(DBGUID_DEFAULT, sql.c_str())) &&
                SUCCEEDED(ct->Execute(nullptr, IID_IRowset, nullptr, nullptr, (IUnknown**)&rs)) && rs) {
                struct Row { DBSTATUS st; DBLENGTH len; wchar_t url[2048]; };
                DBBINDING bd = {};
                bd.iOrdinal = 1;
                bd.obStatus = offsetof(Row, st);
                bd.obLength = offsetof(Row, len);
                bd.obValue = offsetof(Row, url);
                bd.dwPart = DBPART_VALUE | DBPART_LENGTH | DBPART_STATUS;
                bd.dwMemOwner = DBMEMOWNER_CLIENTOWNED;
                bd.eParamIO = DBPARAMIO_NOTPARAM;
                bd.cbMaxLen = sizeof(Row::url);
                bd.wType = DBTYPE_WSTR;
                IAccessor* ac = nullptr;
                HACCESSOR h = 0;
                if (SUCCEEDED(rs->QueryInterface(IID_PPV_ARGS(&ac))) &&
                    SUCCEEDED(ac->CreateAccessor(DBACCESSOR_ROWDATA, 1, &bd, sizeof(Row), &h, nullptr))) {
                    for (;;) {
                        DBCOUNTITEM got = 0;
                        HROW row = 0, *pr = &row;
                        if (rs->GetNextRows(DB_NULL_HCHAPTER, 0, 1, &got, &pr) != S_OK || got == 0) break;
                        Row r = {};
                        if (SUCCEEDED(rs->GetData(row, h, &r)) && r.st == DBSTATUS_S_OK) hits.push_back(r.url);
                        rs->ReleaseRows(got, pr, nullptr, nullptr, nullptr);
                    }
                    ac->ReleaseAccessor(h, nullptr);
                }
                if (ac) ac->Release();
            }
            if (rs) rs->Release();
            if (ct) ct->Release();
            if (cc) cc->Release();
            if (cs) cs->Release();
        }
        if (dbi) { dbi->Uninitialize(); dbi->Release(); }
        di->Release();
    }
    if (SUCCEEDED(ci)) CoUninitialize();

    // 索引にないとき（外付けドライブ・索引の対象外・索引への登録待ち）は、ぷちわーくのファイル検索と同じく
    // フォルダーを直接たどる。範囲は元の場所に残っている一番近いフォルダーの 2 つ上まで、時間は 2 秒まで
    // ネットワークの場所は、つながらないと 1 回ごとに長く待たされるので、たどらない
    bool remote = PathIsUNCW(full.c_str()) != FALSE;
    if (!remote && full.size() >= 3 && full[1] == L':') {
        const wchar_t root[4] = { full[0], L':', L'\\', 0 };
        remote = GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    if (hits.empty() && !remote) {
        // 元の場所に残っている一番近いフォルダーから 2 つ上までを、近い順に並べる
        wstring dir = full;
        PathRemoveFileSpecW(&dir[0]); dir.resize(wcslen(dir.c_str()));
        while (!dir.empty() && !PathIsDirectoryW(dir.c_str())) {
            if (PathIsRootW(dir.c_str())) { dir.clear(); break; }
            PathRemoveFileSpecW(&dir[0]); dir.resize(wcslen(dir.c_str()));
        }
        vector<wstring> chain;
        for (int up = 0; !dir.empty() && up <= 2; up++) {
            chain.push_back(dir);
            if (PathIsRootW(dir.c_str())) break;
            PathRemoveFileSpecW(&dir[0]); dir.resize(wcslen(dir.c_str()));
        }
        // 幅優先で、元の場所に近いフォルダーから先に見る（2 秒で打ち切っても、近くは見終わっている）
        const ULONGLONG until = GetTickCount64() + 2000;
        std::deque<wstring> dirs(chain.begin(), chain.end());
        auto inChain = [&](const wstring& p) {
            for (auto& c : chain) if (_wcsicmp(c.c_str(), p.c_str()) == 0) return true;
            return false;
        };
        while (!dirs.empty() && GetTickCount64() < until) {
            const wstring d = dirs.front();
            dirs.pop_front();
            const wstring base = d.back() == L'\\' ? d : d + L"\\";
            WIN32_FIND_DATAW fd;
            HANDLE fh = FindFirstFileExW((base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                         nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (fh == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;   // つながり先のフォルダーは追わない（同じ所を何度も回らない）
                    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                    const wstring sub = base + fd.cFileName;
                    if (!inChain(sub)) dirs.push_back(sub);   // 近い順の列にすでに入っているフォルダーは二度見ない
                } else if (_wcsicmp(fd.cFileName, name.c_str()) == 0) {
                    hits.push_back(L"file:" + base + fd.cFileName);
                }
            } while (GetTickCount64() < until && FindNextFileW(fh, &fd));
            FindClose(fh);
        }
    }

    wstring best; size_t bestCommon = 0; FILETIME bestTime = {};
    for (wstring cand : hits) {
        // System.ItemUrl は "file:C:/Users/..." の形。ファイル以外（メールなど）は飛ばす
        if (_wcsnicmp(cand.c_str(), L"file:", 5) != 0) continue;
        cand.erase(0, 5);
        std::replace(cand.begin(), cand.end(), L'/', L'\\');
        if (_wcsicmp(cand.c_str(), full.c_str()) == 0) continue;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (_wcsicmp(PathFindFileNameW(cand.c_str()), name.c_str()) != 0 ||
            !GetFileAttributesExW(cand.c_str(), GetFileExInfoStandard, &fa) ||
            (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        size_t common = 0;
        while (common < cand.size() && common < full.size() && towlower(cand[common]) == towlower(full[common])) common++;
        if (best.empty() || common > bestCommon ||
            (common == bestCommon && CompareFileTime(&fa.ftLastWriteTime, &bestTime) > 0)) {
            best = cand; bestCommon = common; bestTime = fa.ftLastWriteTime;
        }
    }
    return best;
}

static int Play(const wstring& arg) {
    wchar_t full[MAX_PATH * 4];
    const DWORD fl = GetFullPathNameW(arg.c_str(), MAX_PATH * 4, full, nullptr);
    if (fl == 0 || fl >= MAX_PATH * 4) wcsncpy_s(full, arg.c_str(), _TRUNCATE);   // 長すぎるときは full に何も入らないので、そのまま使う
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES && wcslen(full) >= MAX_PATH) {
        // 260 文字を超えるパス: そのままでは Windows が読めないので、長いパスの書き方（\\?\）で確かめ、
        // あれば短い名前（8.3 形式）に直して使う。短い名前が無い・まだ長いときは \\?\ の形のまま使う
        const wstring f = full;
        const wstring lp = f.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + f.substr(2) : L"\\\\?\\" + f;
        if (GetFileAttributesW(lp.c_str()) != INVALID_FILE_ATTRIBUTES) {
            wchar_t sh[MAX_PATH * 4] = {};
            const DWORD sl = GetShortPathNameW(lp.c_str(), sh, MAX_PATH * 4);
            wstring s = sl && sl < MAX_PATH * 4 ? wstring(sh) : lp;
            if (s.compare(0, 8, L"\\\\?\\UNC\\") == 0) s = L"\\\\" + s.substr(8);
            else if (s.compare(0, 4, L"\\\\?\\") == 0 && s.size() - 4 < MAX_PATH) s = s.substr(4);
            wcsncpy_s(full, s.c_str(), _TRUNCATE);
        }
    }
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
        // 移動・名前の変更のあとで古い場所から開かれたとき: 同じ名前のファイルを探して、それを開く
        const wstring found = FindMoved(full);
        if (found.empty()) {
            ShowMessage(L"「" + wstring(PathFindFileNameW(full)) + L"」は元の場所にありません。\n"
                        L"移動したか、削除された可能性があります。\n\n元の場所: " + wstring(full));
            return 1;
        }
        wcsncpy_s(full, found.c_str(), _TRUNCATE);
    }
    // ハブが動いていれば渡すだけ。いなければ自分がハブになる
    for (int attempt = 0; attempt < 200; attempt++) {
        HANDLE mx = CreateMutexW(nullptr, FALSE, kHubMutex);
        if (mx && GetLastError() != ERROR_ALREADY_EXISTS) Hub(mx).Run(full);   // 戻らない
        if (mx) CloseHandle(mx);
        if (SendToHub(full)) return 0;
        Sleep(25);
    }
    // ハブと話せないまま（まず起きない）: そのまま純正へ
    OpenInPlayer(full);
    return 0;
}

static int ClearCache() {
    const wstring cache = AppDir() + L"\\cache";
    const ULONGLONG before = TreeSize(cache);
    DeleteTree(cache);
    const ULONGLONG left = TreeSize(cache);
    wchar_t msg[256];
    swprintf_s(msg, L"変換した動画（キャッシュ）を削除しました（%.1f MB）。", (before - left) / 1048576.0);
    wstring text = msg;
    if (left) { swprintf_s(msg, L"\n再生中などで消せなかった分: %.1f MB", left / 1048576.0); text += msg; }
    ShowMessage(text, MB_ICONINFORMATION);
    return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int rc = 0;
    if (argc >= 2) {
        const wstring a = argv[1];
        if (a == L"--clear-cache") rc = ClearCache();
        else if (a == L"--redirect-on") ApplyRedirect();
        else if (a == L"--redirect-off") RemoveRedirect();
        else if (a == L"--repair") { if (Flag(L"RedirectOpen")) ApplyRedirect(); }
        else rc = Play(a);
    }
    LocalFree(argv);
    CoUninitialize();
    return rc;
}
