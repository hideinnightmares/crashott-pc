// Native Xbox 360 XDVDFS (.iso / XISO) inspector and extractor for CrashSetup (launcher/installer.inc).
// Included inside launcher.cpp's anonymous namespace (before installer.inc's AskForDump), so it must
// not include standard library headers here (all needed headers are at the top of launcher.cpp).

struct XisoFileEntry
{
    std::string relPath;  // forward-slash relative path inside the ISO
    uint64_t offset = 0;  // absolute byte offset inside the .iso file
    uint32_t size = 0;
};

struct XisoArchive
{
    uint64_t fileSize = 0;
    uint64_t partitionBase = 0;
    std::vector<XisoFileEntry> files;
    uint64_t totalBytes = 0;
    bool hasShadersDir = false;
    const XisoFileEntry* xexEntry = nullptr;
};

static std::string AsciiLower(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}

static bool IsIsoPath(const fs::path& p)
{
    std::error_code ec;
    if (!fs::is_regular_file(p, ec))
        return false;
    std::string ext = AsciiLower(Narrow(p.extension().wstring()));
    return ext == ".iso" || ext == ".xiso";
}

#ifdef _WIN32
static bool ReadAt64(HANDLE f, uint64_t offset, void* dst, size_t size)
{
    LARGE_INTEGER pos{};
    pos.QuadPart = LONGLONG(offset);
    if (!SetFilePointerEx(f, pos, nullptr, FILE_BEGIN))
        return false;
    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < size)
    {
        DWORD chunk = DWORD(std::min<size_t>(size - done, 16u << 20));
        DWORD got = 0;
        if (!ReadFile(f, out + done, chunk, &got, nullptr) || got == 0)
            return false;
        done += got;
    }
    return true;
}

static std::string Sha256Range(HANDLE f, uint64_t offset, uint64_t size)
{
    std::string hex;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
        BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0)))
    {
        std::vector<uint8_t> buf(1 << 20);
        uint64_t rem = size, pos = offset;
        bool ok = true;
        while (rem > 0)
        {
            size_t take = size_t(std::min<uint64_t>(rem, buf.size()));
            if (!ReadAt64(f, pos, buf.data(), take))
            {
                ok = false;
                break;
            }
            BCryptHashData(hash, buf.data(), ULONG(take), 0);
            pos += take;
            rem -= take;
        }
        uint8_t digest[32];
        if (ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0)))
        {
            char text[65];
            for (int i = 0; i < 32; i++)
                snprintf(text + i * 2, 3, "%02x", digest[i]);
            hex = text;
        }
    }
    if (hash)
        BCryptDestroyHash(hash);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}
#else
static bool ReadAt64(FILE* f, uint64_t offset, void* dst, size_t size)
{
    if (fseeko(f, off_t(offset), SEEK_SET) != 0)
        return false;
    return fread(dst, 1, size, f) == size;
}

static std::string Sha256Range(FILE* f, uint64_t offset, uint64_t size)
{
    Sha256 sha;
    std::vector<uint8_t> buf(1 << 20);
    uint64_t rem = size, pos = offset;
    while (rem > 0)
    {
        size_t take = size_t(std::min<uint64_t>(rem, buf.size()));
        if (!ReadAt64(f, pos, buf.data(), take))
            return {};
        sha.Update(buf.data(), take);
        pos += take;
        rem -= take;
    }
    return sha.Hex();
}
#endif

static uint16_t Le16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
static uint32_t Le32(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

#ifdef _WIN32
using XisoHandle = HANDLE;
#else
using XisoHandle = FILE*;
#endif

static bool WalkXisoDir(XisoHandle f, XisoArchive& arc, uint32_t sector, uint32_t size, const std::string& prefix, int depth)
{
    constexpr uint64_t SECTOR = 2048;
    if (depth > 16)
        return false;
    if (size == 0)
        return true;
    if (size > (32u << 20))
        return false;
    uint64_t tableOff = arc.partitionBase + uint64_t(sector) * SECTOR;
    if (tableOff + size > arc.fileSize)
        return false;
    std::vector<uint8_t> table(size);
    if (!ReadAt64(f, tableOff, table.data(), size))
        return false;

    std::vector<uint32_t> stack = { 0 };
    std::vector<uint8_t> visited(size, 0);
    while (!stack.empty())
    {
        uint32_t off = stack.back();
        stack.pop_back();
        if (off + 14 > size || visited[off])
            continue;
        visited[off] = 1;
        uint16_t left = Le16(table.data() + off);
        uint16_t right = Le16(table.data() + off + 2);
        if (left == 0xFFFF && right == 0xFFFF)
            continue;
        uint32_t entSector = Le32(table.data() + off + 4);
        uint32_t entSize = Le32(table.data() + off + 8);
        uint8_t attr = table[off + 12];
        uint8_t nameLen = table[off + 13];
        if (off + 14 + nameLen > size)
            continue;
        if (left && left != 0xFFFF)
            stack.push_back(uint32_t(left) * 4u);
        if (right && right != 0xFFFF)
            stack.push_back(uint32_t(right) * 4u);

        std::string name(reinterpret_cast<const char*>(table.data() + off + 14), nameLen);
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
            continue;
        std::string rel = prefix.empty() ? name : (prefix + "/" + name);
        if (attr & 0x10)
        {
            if (prefix.empty() && AsciiLower(name) == "shaders")
                arc.hasShadersDir = true;
            if (!WalkXisoDir(f, arc, entSector, entSize, rel, depth + 1))
                return false;
        }
        else
        {
            uint64_t absOff = arc.partitionBase + uint64_t(entSector) * SECTOR;
            if (absOff + entSize > arc.fileSize)
                return false;
            arc.files.push_back({ rel, absOff, entSize });
            arc.totalBytes += entSize;
        }
    }
    return true;
}

static bool InspectXiso(const fs::path& isoPath, XisoArchive& arc, std::string& errEn, std::string& errPt)
{
    constexpr uint64_t SECTOR = 2048;
    constexpr const char MAGIC[20] = { 'M','I','C','R','O','S','O','F','T','*','X','B','O','X','*','M','E','D','I','A' };
    constexpr uint64_t BASES[] = { 0x0ULL, 0x0FD90000ULL, 0x02080000ULL, 0x18300000ULL };

    arc = {};
#ifdef _WIN32
    HANDLE f = CreateFileW(isoPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        errEn = "Could not open this ISO file.";
        errPt = "Não foi possível abrir este arquivo ISO.";
        return false;
    }
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(f, &fsz) || fsz.QuadPart <= 0)
    {
        CloseHandle(f);
        errEn = "This ISO file is empty or unreadable.";
        errPt = "Este arquivo ISO está vazio ou ilegível.";
        return false;
    }
    arc.fileSize = uint64_t(fsz.QuadPart);
#else
    FILE* f = fopen(isoPath.c_str(), "rb");
    if (!f)
    {
        errEn = "Could not open this ISO file.";
        errPt = "Não foi possível abrir este arquivo ISO.";
        return false;
    }
    fseeko(f, 0, SEEK_END);
    arc.fileSize = uint64_t(ftello(f));
#endif
    auto closeF = [&] {
#ifdef _WIN32
        CloseHandle(f);
#else
        fclose(f);
#endif
    };

    uint8_t hdr[SECTOR];
    bool found = false;
    uint32_t rootSector = 0, rootSize = 0;
    for (uint64_t base : BASES)
    {
        uint64_t pos = base + 32 * SECTOR;
        if (pos + SECTOR > arc.fileSize)
            continue;
        if (ReadAt64(f, pos, hdr, SECTOR) && memcmp(hdr, MAGIC, 20) == 0 && memcmp(hdr + 0x7EC, MAGIC, 20) == 0)
        {
            arc.partitionBase = base;
            rootSector = Le32(hdr + 20);
            rootSize = Le32(hdr + 24);
            found = true;
            break;
        }
    }
    if (!found)
    {
        closeF();
        errEn = "This file is not a valid Xbox 360 ISO (XDVDFS partition not found).";
        errPt = "Este arquivo não é um ISO válido de Xbox 360 (partição XDVDFS não encontrada).";
        return false;
    }
    if (!WalkXisoDir(f, arc, rootSector, rootSize, "", 0))
    {
        closeF();
        errEn = "Could not read the directory tree inside this ISO (file may be corrupted or truncated).";
        errPt = "Não foi possível ler os arquivos deste ISO (pode estar corrompido ou incompleto).";
        return false;
    }

    // Verify required Crash of the Titans files exist at root and default.xex SHA-256 matches before extracting.
    static const char* REQUIRED[] = { "default.xex", "default.rcf", "english.rcf", "sound1.rcf", "sound2.rcf" };
    bool have[5] = {};
    for (const auto& e : arc.files)
    {
        if (e.relPath.find('/') != std::string::npos)
            continue;
        std::string low = AsciiLower(e.relPath);
        for (int i = 0; i < 5; ++i)
            if (low == REQUIRED[i])
            {
                have[i] = true;
                if (i == 0)
                    arc.xexEntry = &e;
            }
    }
    std::string missing;
    for (int i = 0; i < 5; ++i)
        if (!have[i])
            missing += (missing.empty() ? "" : ", ") + std::string(REQUIRED[i]);
    if (!arc.hasShadersDir)
        missing += (missing.empty() ? "" : ", ") + std::string("shaders/");
    if (!missing.empty() || !arc.xexEntry)
    {
        closeF();
        errEn = "This ISO is missing Crash of the Titans files: " + missing;
        errPt = "Faltam arquivos do Crash of the Titans neste ISO: " + missing;
        return false;
    }

    std::string digest = Sha256Range(f, arc.xexEntry->offset, arc.xexEntry->size);
    closeF();
    if (digest != DUMP_XEX_SHA256)
    {
        errEn = "This ISO does not contain the supported Crash of the Titans (Xbox 360, title 565507E4) retail disc.";
        errPt = "Este ISO não contém a versão compatível de Crash of the Titans (Xbox 360, título 565507E4).";
        return false;
    }
    Log("[setup] verified Xbox 360 ISO %s (%zu files, %.1f MB, base 0x%llX)",
        Narrow(isoPath.wstring()).c_str(), arc.files.size(), double(arc.totalBytes) / (1024.0 * 1024.0),
        (unsigned long long)arc.partitionBase);
    return true;
}

static fs::path DefaultIsoExtractDir(const fs::path& isoPath)
{
    std::error_code ec;
    fs::path dir = isoPath.parent_path() / (isoPath.stem().wstring() + L"_extracted");
    fs::create_directories(dir, ec);
    if (!ec)
    {
        // Quick write test in case the ISO sits on a read-only mount/drive.
        fs::path probe = dir / L".crashsetup_write_test";
        if (FILE* f = FileOpen(probe, "wb"))
        {
            fclose(f);
            fs::remove(probe, ec);
            return dir;
        }
    }
    fs::path fallback = fs::temp_directory_path(ec) / L"CrashOfTheTitans_ISO_extracted";
    fs::create_directories(fallback, ec);
    return fallback;
}

#ifdef _WIN32
struct XisoUiState
{
    std::atomic<uint64_t> doneBytes{ 0 };
    uint64_t totalBytes = 1;
    std::atomic<int> doneFiles{ 0 };
    int totalFiles = 0;
    std::atomic<bool> cancel{ false };
    std::atomic<bool> finished{ false };
    bool ok = false;
    std::string errorEn, errorPt;
    std::mutex nameMutex;
    std::string currentFile;
    bool pt = false;
};

static LRESULT CALLBACK XisoProgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    XisoUiState* st = reinterpret_cast<XisoUiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_CREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return 0;
    }
    if (msg == WM_CLOSE)
    {
        if (st)
            st->cancel = true;
        return 0;
    }
    if (msg == WM_COMMAND && LOWORD(wParam) == 1001)
    {
        if (st)
            st->cancel = true;
        return 0;
    }
    if (msg == WM_PAINT && st)
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        HBRUSH bg = CreateSolidBrush(RGB(30, 22, 14));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);

        SetBkMode(dc, TRANSPARENT);
        HFONT fontTitle = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT fontBody = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

        SelectObject(dc, fontTitle);
        SetTextColor(dc, RGB(242, 178, 52));
        std::wstring title = st->pt ? L"Extraindo ISO do Crash of the Titans (Xbox 360)..."
                                    : L"Extracting Crash of the Titans (Xbox 360) ISO...";
        RECT rTitle{ 20, 16, rc.right - 20, 44 };
        DrawTextW(dc, title.c_str(), -1, &rTitle, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        // Progress bar
        RECT rBar{ 20, 54, rc.right - 20, 78 };
        HBRUSH barBg = CreateSolidBrush(RGB(56, 44, 30));
        FillRect(dc, &rBar, barBg);
        DeleteObject(barBg);

        uint64_t done = st->doneBytes.load();
        double frac = st->totalBytes ? std::clamp(double(done) / double(st->totalBytes), 0.0, 1.0) : 0.0;
        RECT rFill{ rBar.left + 2, rBar.top + 2, rBar.left + 2 + int((rBar.right - rBar.left - 4) * frac), rBar.bottom - 2 };
        if (rFill.right > rFill.left)
        {
            HBRUSH barFg = CreateSolidBrush(RGB(76, 194, 96));
            FillRect(dc, &rFill, barFg);
            DeleteObject(barFg);
        }

        SelectObject(dc, fontBody);
        SetTextColor(dc, RGB(236, 226, 204));
        std::string cur;
        {
            std::lock_guard lock(st->nameMutex);
            cur = st->currentFile;
        }
        char line[256];
        snprintf(line, sizeof(line), "%d%%   (%.0f / %.0f MB)   %d/%d   %s",
                 int(frac * 100.0 + 0.5), double(done) / (1024.0 * 1024.0),
                 double(st->totalBytes) / (1024.0 * 1024.0), st->doneFiles.load(), st->totalFiles, cur.c_str());
        std::wstring wline = Widen(line);
        RECT rSub{ 20, 88, rc.right - 115, 114 };
        DrawTextW(dc, wline.c_str(), -1, &rSub, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

        DeleteObject(fontTitle);
        DeleteObject(fontBody);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
#endif

static bool ExtractXisoArchive(const fs::path& isoPath, const XisoArchive& arc, const fs::path& outDir,
                               HWND owner, bool pt, std::string& errEn, std::string& errPt)
{
    auto worker = [&](auto onProgress, auto isCancelled, std::string& outEn, std::string& outPt) -> bool {
#ifdef _WIN32
        HANDLE src = CreateFileW(isoPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (src == INVALID_HANDLE_VALUE)
        {
            outEn = "Could not open the ISO file for extraction.";
            outPt = "Não foi possível abrir o arquivo ISO para extração.";
            return false;
        }
#else
        FILE* src = fopen(isoPath.c_str(), "rb");
        if (!src)
        {
            outEn = "Could not open the ISO file for extraction.";
            outPt = "Não foi possível abrir o arquivo ISO para extração.";
            return false;
        }
#endif
        std::vector<uint8_t> buf(4u << 20);
        uint64_t writtenTotal = 0;
        int fileCount = 0;
        bool ok = true;

        for (const auto& entry : arc.files)
        {
            if (isCancelled())
            {
                ok = false;
                outEn = "ISO extraction cancelled.";
                outPt = "Extração do ISO cancelada.";
                break;
            }
            onProgress(writtenTotal, fileCount, entry.relPath);
            fs::path target = outDir / fs::path(Widen(entry.relPath));
            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);

#ifdef _WIN32
            HANDLE dst = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (dst == INVALID_HANDLE_VALUE)
            {
                ok = false;
                outEn = "Could not write extracted file (check disk space): " + entry.relPath;
                outPt = "Não foi possível gravar arquivo extraído (verifique o espaço em disco): " + entry.relPath;
                break;
            }
            LARGE_INTEGER pos{};
            pos.QuadPart = LONGLONG(entry.offset);
            if (!SetFilePointerEx(src, pos, nullptr, FILE_BEGIN))
            {
                CloseHandle(dst);
                ok = false;
                outEn = "Failed to seek inside ISO: " + entry.relPath;
                outPt = "Erro ao ler posição no ISO: " + entry.relPath;
                break;
            }
            uint64_t rem = entry.size;
            while (rem > 0)
            {
                if (isCancelled())
                {
                    ok = false;
                    outEn = "ISO extraction cancelled.";
                    outPt = "Extração do ISO cancelada.";
                    break;
                }
                DWORD want = DWORD(std::min<uint64_t>(rem, buf.size()));
                DWORD got = 0, put = 0;
                if (!ReadFile(src, buf.data(), want, &got, nullptr) || got == 0)
                {
                    ok = false;
                    outEn = "Unexpected end of ISO while reading: " + entry.relPath;
                    outPt = "Fim inesperado do ISO ao ler: " + entry.relPath;
                    break;
                }
                if (!WriteFile(dst, buf.data(), got, &put, nullptr) || put != got)
                {
                    ok = false;
                    outEn = "Disk write failed (check free space): " + entry.relPath;
                    outPt = "Falha ao gravar no disco (verifique o espaço livre): " + entry.relPath;
                    break;
                }
                rem -= got;
                writtenTotal += got;
                onProgress(writtenTotal, fileCount, entry.relPath);
            }
            CloseHandle(dst);
            if (!ok)
                break;
#else
            FILE* dst = fopen(target.c_str(), "wb");
            if (!dst)
            {
                ok = false;
                outEn = "Could not write extracted file: " + entry.relPath;
                outPt = "Não foi possível gravar arquivo extraído: " + entry.relPath;
                break;
            }
            fseeko(src, off_t(entry.offset), SEEK_SET);
            uint64_t rem = entry.size;
            while (rem > 0)
            {
                size_t want = size_t(std::min<uint64_t>(rem, buf.size()));
                size_t got = fread(buf.data(), 1, want, src);
                if (got == 0 || fwrite(buf.data(), 1, got, dst) != got)
                {
                    ok = false;
                    outEn = "Failed while extracting: " + entry.relPath;
                    outPt = "Falha ao extrair: " + entry.relPath;
                    break;
                }
                rem -= got;
                writtenTotal += got;
                onProgress(writtenTotal, fileCount, entry.relPath);
            }
            fclose(dst);
            if (!ok)
                break;
#endif
            fileCount++;
            onProgress(writtenTotal, fileCount, entry.relPath);
        }
#ifdef _WIN32
        CloseHandle(src);
#else
        fclose(src);
#endif
        return ok;
    };

#ifdef _WIN32
    XisoUiState st;
    st.totalBytes = std::max<uint64_t>(arc.totalBytes, 1);
    st.totalFiles = int(arc.files.size());
    st.pt = pt;

    static bool regDone = false;
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    if (!regDone)
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = XisoProgWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = L"CrashSetupXisoProgress";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        regDone = true;
    }

    int w = 520, h = 152;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"CrashSetupXisoProgress",
                                pt ? L"Crash of the Titans - Extraindo ISO" : L"Crash of the Titans - Extracting ISO",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, sx, sy, w, h, owner, nullptr, hinst, &st);
    CreateWindowW(L"BUTTON", pt ? L"Cancelar" : L"Cancel", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                  w - 118, 82, 86, 28, hwnd, reinterpret_cast<HMENU>(1001), hinst, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    std::thread th([&] {
        st.ok = worker(
            [&](uint64_t bytes, int files, const std::string& name) {
                st.doneBytes = bytes;
                st.doneFiles = files;
                std::lock_guard lock(st.nameMutex);
                st.currentFile = name;
            },
            [&] { return st.cancel.load(); },
            st.errorEn, st.errorPt);
        st.finished = true;
    });

    while (!st.finished.load())
    {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        Sleep(40);
    }
    th.join();
    DestroyWindow(hwnd);
    errEn = st.errorEn;
    errPt = st.errorPt;
    return st.ok;
#else
    (void)owner;
    (void)pt;
    return worker([](uint64_t, int, const std::string&) {}, [] { return false; }, errEn, errPt);
#endif
}
