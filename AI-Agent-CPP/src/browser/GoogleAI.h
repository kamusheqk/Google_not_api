
#pragma once

#include <string>
#include <vector>
#include <functional>

struct BrowserTarget
{
    std::string id;
    std::string type;
    std::string title;
    std::string url;
    std::string webSocketDebuggerUrl;
};

class GoogleAI
{
public:
    bool hideBrowser = true;
    bool Connect();
    bool EnsureBrowserDebug();
    bool IsConnected() const;
    bool IsBrowserAlive() const;
    bool bringToFront = false;
    bool restoreBrowser = true;
    std::vector<BrowserTarget> GetTabs();

    bool OpenAiMode(const BrowserTarget &target, std::string &result);
    bool SendPrompt(
        const BrowserTarget &target,
        const std::string &prompt,
        std::string &responseText,
        const std::function<void(const std::string &)> &onUpdate
    );
    bool CaptureScreenshot(
        const BrowserTarget &target,
        int x,
        int y,
        int width,
        int height,
        std::string &result
    );
    bool EvaluateJs(
        const BrowserTarget &target,
        const std::string &script,
        std::string &result
    );
    bool AttachFile(
        const BrowserTarget &target,
        const std::string &filePath
    );
    std::string GetLastError() const;

private:
    bool IsPortOpen() const;
    bool StartBrowser();
    bool HttpGet(const std::wstring &path, std::string &response);

    std::string m_LastError;
    bool m_Connected = false;
};
