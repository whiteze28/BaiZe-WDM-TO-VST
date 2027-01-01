//------------------------------------------------------------------------------
// BaiZeUpdater.cpp - WinHTTP client + BCrypt SHA-256 verification + self-swap
//------------------------------------------------------------------------------
#include "BaiZeUpdater.h"
#include "BzTheme.h"

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <vector>

namespace
{
struct ScopedWinHttp
{
    HINTERNET h = nullptr;
    explicit ScopedWinHttp(HINTERNET handle = nullptr) : h(handle) {}
    ~ScopedWinHttp() { if (h) WinHttpCloseHandle(h); }
    ScopedWinHttp(const ScopedWinHttp&) = delete;
    ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
    operator HINTERNET() const { return h; }
};

bool httpGetBytes(const juce::String& urlStr,
                  std::vector<uint8_t>& outData,
                  juce::String& outError)
{
    const std::wstring wUrl = urlStr.trim().toWideCharPointer();
    if (wUrl.empty())
    {
        outError = BzUi::C("\xe6\x9b\xb4\xe6\x96\xb0\xe6\xb8\x85\xe5\x8d\x95\x20\x55\x52\x4c\x20\xe4\xb8\xba\xe7\xa9\xba");
        return false;
    }

    URL_COMPONENTS uc {};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] {};
    wchar_t pathBuf[2048] {};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(wUrl.c_str(), (DWORD)wUrl.size(), 0, &uc))
    {
        outError = BzUi::C("URL \xe6\xa0\xbc\xe5\xbc\x8f\xe6\x97\xa0\xe6\x95\x88"); // "URL 格式无效"
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS)
    {
        outError = BzUi::C("\xe4\xbb\x85\xe6\x94\xaf\xe6\x8c\x81 HTTPS \xe5\x8d\x8f\xe8\xae\xae");
        return false;
    }

    ScopedWinHttp session(WinHttpOpen(L"BaiZeControl/1.0",
                                      WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session)
    {
        outError = juce::String::formatted("WinHttpOpen failed (%lu)", GetLastError());
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 8000, 10000, 20000);

    ScopedWinHttp conn(WinHttpConnect(session, hostBuf, uc.nPort, 0));
    if (!conn)
    {
        outError = juce::String::formatted("WinHttpConnect failed (%lu)", GetLastError());
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    ScopedWinHttp req(WinHttpOpenRequest(conn, L"GET",
                                         pathBuf[0] ? pathBuf : L"/",
                                         nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req)
    {
        outError = juce::String::formatted("WinHttpOpenRequest failed (%lu)", GetLastError());
        return false;
    }

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr))
    {
        outError = BzUi::C("\xe8\xbf\x9e\xe6\x8e\xa5\xe6\x9b\xb4\xe6\x96\xb0\xe6\x9c\x8d\xe5\x8a\xa1\xe5\x99\xa8\xe5\xa4\xb1\xe8\xb4\xa5")
                   + " (" + juce::String((int)GetLastError()) + ")";
        return false;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX) && status >= 400)
    {
        outError = juce::String::formatted("HTTP %lu", status);
        return false;
    }

    outData.clear();
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0)
    {
        const size_t cur = outData.size();
        if (cur + avail > 128u * 1024u * 1024u) // 128 MB safety cap
        {
            outError = "Payload exceeds 128 MB limit";
            return false;
        }
        outData.resize(cur + avail);
        DWORD readBytes = 0;
        if (!WinHttpReadData(req, outData.data() + cur, avail, &readBytes))
        {
            outError = juce::String::formatted("WinHttpReadData failed (%lu)", GetLastError());
            return false;
        }
        outData.resize(cur + readBytes);
    }

    return true;
}

bool httpDownloadToFileSha256(const juce::String& urlStr,
                               const juce::File& tempFile,
                               juce::String& outActualSha256,
                               juce::String& outError)
{
    const std::wstring wUrl = urlStr.trim().toWideCharPointer();
    if (wUrl.empty())
    {
        outError = BzUi::C("\xe4\xb8\x8b\xe8\xbd\xbd URL \xe4\xb8\xba\xe7\xa9\xba");
        return false;
    }

    URL_COMPONENTS uc {};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] {};
    wchar_t pathBuf[2048] {};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(wUrl.c_str(), (DWORD)wUrl.size(), 0, &uc))
    {
        outError = BzUi::C("URL \xe6\xa0\xbc\xe5\xbc\x8f\xe6\x97\xa0\xe6\x95\x88");
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS)
    {
        outError = BzUi::C("\xe4\xbb\x85\xe6\x94\xaf\xe6\x8c\x81 HTTPS \xe5\x8d\x8f\xe8\xae\xae");
        return false;
    }

    ScopedWinHttp session(WinHttpOpen(L"BaiZeControl/1.0",
                                      WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session)
    {
        outError = juce::String::formatted("WinHttpOpen failed (%lu)", GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session, 5000, 8000, 10000, 20000);

    ScopedWinHttp conn(WinHttpConnect(session, hostBuf, uc.nPort, 0));
    if (!conn)
    {
        outError = juce::String::formatted("WinHttpConnect failed (%lu)", GetLastError());
        return false;
    }

    ScopedWinHttp req(WinHttpOpenRequest(conn, L"GET",
                                         pathBuf[0] ? pathBuf : L"/",
                                         nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!req ||
        !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr))
    {
        outError = BzUi::C("\xe8\xbf\x9e\xe6\x8e\xa5\xe6\x9b\xb4\xe6\x96\xb0\xe6\x9c\x8d\xe5\x8a\xa1\xe5\x99\xa8\xe5\xa4\xb1\xe8\xb4\xa5")
                   + " (" + juce::String((int)GetLastError()) + ")";
        return false;
    }

    DWORD status = 0, statusSize = sizeof(status);
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                            WINHTTP_NO_HEADER_INDEX) && status >= 400)
    {
        outError = juce::String::formatted("HTTP %lu", status);
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
    {
        outError = "BCryptOpenAlgorithmProvider failed";
        return false;
    }
    DWORD objLen = 0, cbData = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH,
                      reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0);
    std::vector<UCHAR> hashObj(objLen);
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), objLen, nullptr, 0, 0) != 0)
    {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        outError = "BCryptCreateHash failed";
        return false;
    }

    tempFile.getParentDirectory().createDirectory();
    tempFile.deleteFile();
    HANDLE hOut = CreateFileW(tempFile.getFullPathName().toWideCharPointer(),
                              GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE)
    {
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        outError = BzUi::C("\xe5\x88\x9b\xe5\xbb\xba\xe4\xb8\xb4\xe6\x97\xb6\xe6\x96\x87\xe4\xbb\xb6\xe5\xa4\xb1\xe8\xb4\xa5");
        return false;
    }

    bool ok = true;
    uint64_t totalBytes = 0;
    std::vector<uint8_t> buf(65536);
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(req, &avail) && avail > 0)
    {
        DWORD remaining = avail;
        while (remaining > 0)
        {
            const DWORD chunk = (remaining > (DWORD)buf.size()) ? (DWORD)buf.size() : remaining;
            DWORD readBytes = 0;
            if (!WinHttpReadData(req, buf.data(), chunk, &readBytes))
            {
                outError = juce::String::formatted("WinHttpReadData failed (%lu)", GetLastError());
                ok = false;
                break;
            }
            if (readBytes == 0)
                break;
            totalBytes += readBytes;
            if (totalBytes > 512ULL * 1024ULL * 1024ULL)
            {
                outError = "Payload exceeds 512 MB limit";
                ok = false;
                break;
            }
            if (BCryptHashData(hHash, buf.data(), readBytes, 0) != 0)
            {
                outError = "BCryptHashData failed";
                ok = false;
                break;
            }
            DWORD written = 0;
            if (!WriteFile(hOut, buf.data(), readBytes, &written, nullptr) || written != readBytes)
            {
                outError = BzUi::C("\xe5\x86\x99\xe5\x85\xa5\xe4\xb8\x8b\xe8\xbd\xbd\xe6\x96\x87\xe4\xbb\xb6\xe5\xa4\xb1\xe8\xb4\xa5");
                ok = false;
                break;
            }
            remaining -= readBytes;
        }
        if (!ok)
            break;
    }

    CloseHandle(hOut);

    if (ok)
    {
        UCHAR digest[32] {};
        if (BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0)
            outActualSha256 = juce::String::toHexString(digest, sizeof(digest)).removeCharacters(" ").toLowerCase();
        else
        {
            outError = "BCryptFinishHash failed";
            ok = false;
        }
    }

    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    if (!ok)
        tempFile.deleteFile();
    return ok;
}

int extractTrailingNumber(const juce::String& s)
{
    const juce::String t = s.trimEnd();
    int end = t.length();
    if (end <= 0)
        return 0;
    int start = end;
    while (start > 0 && juce::CharacterFunctions::isDigit(t[start - 1]))
        --start;
    if (start == end)
        return 0;
    return t.substring(start, end).getIntValue();
}

} // namespace

juce::String BaiZeUpdater::sampleManifestJson()
{
    return "{\n"
           "  \"control\": {\n"
           "    \"version\": \"1.0.1\",\n"
           "    \"url\": \"https://your-server.example.com/baize/BaiZeControl.exe\",\n"
           "    \"sha256\": \"<64-hex-sha256>\"\n"
           "  },\n"
           "  \"driver\": {\n"
           "    \"version\": \"build43\",\n"
           "    \"driverVer\": \"12/30/2026,2.18.50.862\",\n"
           "    \"url\": \"https://your-server.example.com/baize/BaiZeAudio_WDM_Driver_Setup.exe\",\n"
           "    \"sha256\": \"<64-hex-sha256>\"\n"
           "  },\n"
           "  \"plugins\": {\n"
           "    \"version\": \"1.2.25\"\n"
           "  },\n"
           "  \"notes\": \"Release notes shown inside BaiZeControl\"\n"
           "}";
}

int BaiZeUpdater::compareVersions(const juce::String& a, const juce::String& b)
{
    auto pa = juce::StringArray::fromTokens(a.trim(), ".", "");
    auto pb = juce::StringArray::fromTokens(b.trim(), ".", "");
    const int n = juce::jmax(pa.size(), pb.size());
    for (int i = 0; i < n; ++i)
    {
        const int va = (i < pa.size()) ? pa[i].getIntValue() : 0;
        const int vb = (i < pb.size()) ? pb[i].getIntValue() : 0;
        if (va != vb)
            return (va > vb) ? 1 : -1;
    }
    return 0;
}

UpdateCheckOutcome BaiZeUpdater::checkManifestSync(const juce::String& url,
                                                   const juce::String& localControlVer,
                                                   const juce::String& localDriverBuild,
                                                   const juce::String& localPluginsVer)
{
    UpdateCheckOutcome out;
    std::vector<uint8_t> bytes;
    juce::String err;
    if (!httpGetBytes(url, bytes, err))
    {
        out.statusMessage = err;
        return out;
    }

    const juce::String text = juce::String::fromUTF8(reinterpret_cast<const char*>(bytes.data()),
                                                     (int)bytes.size());
    const auto parsed = juce::JSON::parse(text);
    auto* root = parsed.getDynamicObject();
    if (!root)
    {
        out.statusMessage = BzUi::C("\xe6\x9b\xb4\xe6\x96\xb0\xe6\xb8\x85\xe5\x8d\x95 JSON \xe8\xa7\xa3\xe6\x9e\x90\xe5\xa4\xb1\xe8\xb4\xa5");
        return out;
    }

    if (auto* ctrl = root->getProperty("control").getDynamicObject())
    {
        out.remote.controlVersion = ctrl->getProperty("version").toString();
        out.remote.controlUrl     = ctrl->getProperty("url").toString();
        out.remote.controlSha256  = ctrl->getProperty("sha256").toString().trim().toUpperCase();
    }
    if (auto* drv = root->getProperty("driver").getDynamicObject())
    {
        out.remote.driverBuild  = drv->getProperty("version").toString();
        out.remote.driverVer    = drv->getProperty("driverVer").toString();
        out.remote.driverUrl    = drv->getProperty("url").toString();
        out.remote.driverSha256 = drv->getProperty("sha256").toString().trim().toUpperCase();
    }
    if (auto* plg = root->getProperty("plugins").getDynamicObject())
        out.remote.pluginsVersion = plg->getProperty("version").toString();

    out.remote.notes = root->getProperty("notes").toString();
    out.remote.valid = true;

    if (out.remote.controlVersion.isNotEmpty() &&
        compareVersions(out.remote.controlVersion, localControlVer) > 0)
        out.hasControlUpdate = true;

    if (out.remote.driverBuild.isNotEmpty() &&
        (localDriverBuild.isEmpty() ||
         extractTrailingNumber(out.remote.driverBuild) > extractTrailingNumber(localDriverBuild)))
        out.hasDriverUpdate = true;

    if (out.remote.pluginsVersion.isNotEmpty() && localPluginsVer.isNotEmpty() &&
        compareVersions(out.remote.pluginsVersion, localPluginsVer) > 0)
        out.hasPluginUpdate = true;

    out.ok = true;
    // P1-3.3: only control/driver updates have a download URL in the UI; a
    // plugin-only update must not claim "can download update" while the button
    // stays disabled.
    if (out.hasControlUpdate || out.hasDriverUpdate)
        out.statusMessage = BzUi::C("\xe5\x8f\x91\xe7\x8e\xb0\xe6\x96\xb0\xe7\x89\x88\xe6\x9c\xac\xef\xbc\x8c\xe5\x8f\xaf\xe4\xb8\x8b\xe8\xbd\xbd\xe6\x9b\xb4\xe6\x96\xb0"); // "发现新版本，可下载更新"
    else if (out.hasPluginUpdate)
        out.statusMessage = BzUi::C("\xe6\x8f\x92\xe4\xbb\xb6\xe6\x9c\x89\xe6\x96\xb0\xe7\x89\x88\xe6\x9c\xac\xef\xbc\x8c\xe8\xaf\xb7\xe9\x80\x9a\xe8\xbf\x87\xe5\xae\x8c\xe6\x95\xb4\xe5\xae\x89\xe8\xa3\x85\xe5\x8c\x85\xe6\x9b\xb4\xe6\x96\xb0"); // 插件有新版本，请通过完整安装包更新
    else
        out.statusMessage = BzUi::C("\xe5\xbd\x93\xe5\x89\x8d\xe5\xb7\xb2\xe6\x98\xaf\xe6\x9c\x80\xe6\x96\xb0\xe7\x89\x88\xe6\x9c\xac"); // "当前已是最新版本"

    return out;
}

bool BaiZeUpdater::downloadAndVerifySync(const juce::String& url,
                                         const juce::String& expectedSha256,
                                         const juce::File& targetFile,
                                         juce::String& outMessage)
{
    const juce::String expectedNorm = expectedSha256.trim().toLowerCase();
    if (expectedNorm.isEmpty())
    {
        outMessage = "Missing SHA-256 checksum in manifest";
        return false;
    }

    const juce::File partFile = targetFile.getSiblingFile(targetFile.getFileName() + ".part");
    juce::String actual;
    if (!httpDownloadToFileSha256(url, partFile, actual, outMessage))
        return false;

    if (expectedNorm != actual)
    {
        partFile.deleteFile();
        outMessage = juce::String::formatted("SHA-256 mismatch: expected %s got %s",
                                             expectedNorm.toRawUTF8(), actual.toRawUTF8());
        return false;
    }

    targetFile.getParentDirectory().createDirectory();
    if (!MoveFileExW(partFile.getFullPathName().toWideCharPointer(),
                     targetFile.getFullPathName().toWideCharPointer(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        partFile.deleteFile();
        outMessage = BzUi::C("\xe5\x86\x99\xe5\x85\xa5\xe4\xb8\x8b\xe8\xbd\xbd\xe6\x96\x87\xe4\xbb\xb6\xe5\xa4\xb1\xe8\xb4\xa5");
        return false;
    }

    outMessage = BzUi::C("\xe4\xb8\x8b\xe8\xbd\xbd\xe5\xb9\xb6\xe6\xa0\xa1\xe9\xaa\x8c\xe9\x80\x9a\xe8\xbf\x87")
                 + " (" + actual.substring(0, 12) + ")";
    return true;
}

bool BaiZeUpdater::launchDownloadedUpdate(const juce::File& downloadedFile,
                                          juce::String& outMessage)
{
    if (!downloadedFile.existsAsFile())
    {
        outMessage = BzUi::C("\xe6\x9b\xb4\xe6\x96\xb0\xe6\x96\x87\xe4\xbb\xb6\xe4\xb8\x8d\xe5\xad\x98\xe5\x9c\xa8");
        return false;
    }

    // If this is a self-binary swap for BaiZeControl.exe, spawn a detached
    // UTF-16LE -EncodedCommand PowerShell script that waits on our exact PID,
    // replaces the exe with retries, and relaunches it (auto-elevating if needed).
    if (downloadedFile.getFileName().equalsIgnoreCase("BaiZeControl.exe.new"))
    {
        wchar_t selfPath[MAX_PATH] {};
        if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) == 0)
            return false;

        auto psEscapeSingle = [](const juce::String& v) {
            return v.replace("'", "''");
        };
        const DWORD pid = GetCurrentProcessId();
        const juce::String src = psEscapeSingle(downloadedFile.getFullPathName());
        const juce::String dst = psEscapeSingle(juce::String(selfPath));
        const juce::String psScript =
            "$p=Get-Process -Id " + juce::String((uint64_t)pid) + " -ErrorAction SilentlyContinue;"
            "if($p){try{$p.WaitForExit(15000)|Out-Null}catch{}};"
            "$moved=$false;"
            "for($i=0;$i -lt 10;$i++){try{Move-Item -LiteralPath '" + src + "' -Destination '" + dst + "' -Force -ErrorAction Stop;$moved=$true;break}catch{Start-Sleep -Milliseconds 300}};"
            "if(-not $moved){exit 1};"
            // P1-3.3: the .new file was downloaded into %TEMP% (weak inherited
            // ACL); reset it to the destination directory's inherited security
            // before launching it.
            "try{& icacls.exe '" + dst + "' /reset /Q | Out-Null}catch{};"
            "Start-Process -FilePath '" + dst + "'";
        const juce::String encoded = juce::Base64::toBase64(
            psScript.toWideCharPointer(),
            wcslen(psScript.toWideCharPointer()) * sizeof(wchar_t));
        const juce::String args = "-NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " + encoded;

        const bool needElevate = !juce::File(selfPath).getParentDirectory().hasWriteAccess();
        const auto r = ShellExecuteW(nullptr, needElevate ? L"runas" : L"open", L"powershell.exe",
                                     args.toWideCharPointer(), nullptr, SW_HIDE);
        if (reinterpret_cast<INT_PTR>(r) <= 32)
        {
            outMessage = BzUi::C("\xe5\x90\xaf\xe5\x8a\xa8\xe8\x87\xaa\xe6\x9b\xb4\xe6\x96\xb0\xe8\x84\x9a\xe6\x9c\xac\xe5\xa4\xb1\xe8\xb4\xa5");
            return false;
        }
        outMessage = BzUi::C("\xe6\xad\xa3\xe5\x9c\xa8\xe9\x87\x8d\xe5\x90\xaf\xe5\xba\x94\xe7\x94\xa8\xe5\xae\x8c\xe6\x88\x90\xe6\x9b\xb4\xe6\x96\xb0...");
        return true;
    }

    // Installer package (.exe): elevate and execute.
    const auto r = ShellExecuteW(nullptr, L"runas",
                                 downloadedFile.getFullPathName().toWideCharPointer(),
                                 nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(r) <= 32)
    {
        outMessage = BzUi::C("\xe5\x90\xaf\xe5\x8a\xa8\xe5\xae\x89\xe8\xa3\x85\xe7\xa8\x8b\xe5\xba\x8f\xe5\xa4\xb1\xe8\xb4\xa5");
        return false;
    }
    outMessage = BzUi::C("\xe5\xb7\xb2\xe5\x90\xaf\xe5\x8a\xa8\xe6\x9b\xb4\xe6\x96\xb0\xe5\xae\x89\xe8\xa3\x85\xe7\xa8\x8b\xe5\xba\x8f");
    return true;
}
