
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <tchar.h>
#include <string>
#include <vector>
#include <exception>
#include "browser/GoogleAI.h"
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include <thread>
#include <chrono>
#include <memory>
#include <mutex>
#include <atomic>
#include <fstream>
#include <cstdint>
#include "Computer/ScreenCapture.h"
#include "Computer/InputController.h"
#include <cstring>
#include <shellapi.h>
#include <UIAutomation.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#include <map>
#include <algorithm>
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

static ID3D11Device *g_pd3dDevice = nullptr;
static ID3D11DeviceContext *g_pd3dDeviceContext = nullptr;
static IDXGISwapChain *g_pSwapChain = nullptr;
static ID3D11RenderTargetView *g_mainRenderTargetView = nullptr;

struct ChatSession
{
    std::string title;
    std::vector<std::string> messages;
};

static std::vector<std::string> g_Messages = {
    "AI Agent запущен.",
    "Для работы запустите браузер. Если ещё не запущен: нажмите на кнопку слева ^Подключить Google^"
};

static std::vector<ChatSession> g_Chats;
static int g_ActiveChatIndex = 0;
static bool g_ShowHistory = false;

static char g_Input[2048] = "";
static bool g_AttachHistory = false;
static GoogleAI g_GoogleAI;

static std::thread g_BrowserThread;
static std::mutex g_BrowserMutex;
static std::atomic<bool> g_BrowserConnecting = false;

static std::thread g_SendThread;
static std::atomic<bool> g_Sending = false;
static std::string g_StreamTarget;
static size_t g_StreamDisplayedBytes = 0;
static size_t g_StreamResponseIndex = 0;
static float g_StreamAccumulator = 0.0f;
static bool g_StreamTyping = false;
static bool g_StreamFinished = false;
static std::string g_BrowserStatus = "Браузер не подключён";
static int g_BrowserTabsCount = 0;
static BrowserTarget g_GoogleTarget;
static bool g_HasGoogleTarget = false;

static ImFont *g_FontRegular = nullptr;
static ImFont *g_FontBold = nullptr;
static ImFont *g_FontItalic = nullptr;
static ImFont *g_FontBoldItalic = nullptr;

static const char *MARK_BOLD = "\xEE\x80\x80";   // U+E000
static const char *MARK_ITALIC = "\xEE\x80\x81"; // U+E001
static const char *MARK_CODE = "\xEE\x80\x82";   // U+E002

static std::string StripMarkers(std::string s)
{
    for(const char *m : { MARK_BOLD, MARK_ITALIC, MARK_CODE })
    {
        size_t p;
        while((p = s.find(m)) != std::string::npos)
            s.erase(p, 3);
    }
    return s;
}

static ImFont *LoadFontIfExists(const char *path, const ImFontConfig &cfg, const ImWchar *ranges)
{
    if(!std::ifstream(path).good())
        return nullptr;

    return ImGui::GetIO().Fonts->AddFontFromFileTTF(path, 17.0f, &cfg, ranges);
}
static std::atomic<bool> g_RulesSent = false;   // правила уже отправлены в этой сессии Google
static size_t g_HistoryCutoff = 0;              // сообщения до этого индекса - "предыдущая переписка"
static const size_t kMaxPromptChars = 8192;

static size_t Utf8Count(const std::string &s)
{
    size_t n = 0;
    for(unsigned char c : s)
        if((c & 0xC0) != 0x80)
            ++n;
    return n;
}

static std::string Utf8First(const std::string &s, size_t maxChars)
{
    size_t chars = 0;
    size_t i = 0;

    while(i < s.size())
    {
        size_t next = i + 1;
        while(next < s.size() && (static_cast<unsigned char>(s[next]) & 0xC0) == 0x80)
            ++next;

        if(chars + 1 > maxChars)
            break;

        ++chars;
        i = next;
    }

    return s.substr(0, i);
}

static std::string Utf8Last(const std::string &s, size_t maxChars)
{
    size_t chars = 0;
    size_t i = s.size();

    while(i > 0)
    {
        size_t j = i - 1;
        while(j > 0 && (static_cast<unsigned char>(s[j]) & 0xC0) == 0x80)
            --j;

        if(chars + 1 > maxChars)
            break;

        ++chars;
        i = j;
    }

    return s.substr(i);
}

static void ReplaceAll(std::string &s, const std::string &from, const std::string &to)
{
    size_t pos = 0;
    while((pos = s.find(from, pos)) != std::string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

void SaveChats()
{
    if(g_Chats.empty())
        g_Chats.push_back({"Новый чат", g_Messages});

    if(g_ActiveChatIndex < 0 ||
        g_ActiveChatIndex >= static_cast<int>(g_Chats.size()))
        g_ActiveChatIndex = 0;

    g_Chats[g_ActiveChatIndex].messages = g_Messages;

    if(g_Chats[g_ActiveChatIndex].title.empty())
        g_Chats[g_ActiveChatIndex].title = "Новый чат";

    std::ofstream file("chats.dat", std::ios::binary);
    if(!file.is_open())
        return;

    const uint32_t magic = 0x43484154;
    uint32_t count = static_cast<uint32_t>(g_Chats.size());

    file.write(reinterpret_cast<const char *>(&magic), sizeof(magic));
    file.write(reinterpret_cast<const char *>(&count), sizeof(count));
    file.write(reinterpret_cast<const char *>(&g_ActiveChatIndex), sizeof(g_ActiveChatIndex));

    for(const ChatSession &chat : g_Chats)
    {
        uint32_t titleLength = static_cast<uint32_t>(chat.title.size());
        uint32_t messageCount = static_cast<uint32_t>(chat.messages.size());

        file.write(reinterpret_cast<const char *>(&titleLength), sizeof(titleLength));
        file.write(chat.title.data(), titleLength);
        file.write(reinterpret_cast<const char *>(&messageCount), sizeof(messageCount));

        for(const std::string &message : chat.messages)
        {
            uint32_t length = static_cast<uint32_t>(message.size());
            file.write(reinterpret_cast<const char *>(&length), sizeof(length));
            file.write(message.data(), length);
        }
    }
}

void LoadChats()
{
    std::ifstream file("chats.dat", std::ios::binary);

    if(!file.is_open())
    {
        g_Chats.push_back({"Новый чат", g_Messages});
        g_ActiveChatIndex = 0;
        return;
    }

    uint32_t magic = 0;
    uint32_t count = 0;

    file.read(reinterpret_cast<char *>(&magic), sizeof(magic));
    file.read(reinterpret_cast<char *>(&count), sizeof(count));

    if(!file || magic != 0x43484154 || count == 0 || count > 1000)
    {
        g_Chats.push_back({"Новый чат", g_Messages});
        g_ActiveChatIndex = 0;
        return;
    }

    int activeIndex = 0;
    file.read(reinterpret_cast<char *>(&activeIndex), sizeof(activeIndex));

    if(!file)
        return;

    std::vector<ChatSession> loadedChats;

    for(uint32_t i = 0; i < count; ++i)
    {
        ChatSession chat;
        uint32_t titleLength = 0;
        uint32_t messageCount = 0;

        file.read(reinterpret_cast<char *>(&titleLength), sizeof(titleLength));

        if(!file || titleLength > 4096)
            return;

        chat.title.resize(titleLength);
        file.read(chat.title.data(), titleLength);
        file.read(reinterpret_cast<char *>(&messageCount), sizeof(messageCount));

        if(!file || messageCount > 10000)
            return;

        for(uint32_t j = 0; j < messageCount; ++j)
        {
            uint32_t length = 0;
            file.read(reinterpret_cast<char *>(&length), sizeof(length));

            if(!file || length > 10 * 1024 * 1024)
                return;

            std::string message(length, '\0');
            file.read(message.data(), length);

            if(!file)
                return;

            chat.messages.push_back(std::move(message));
        }

        loadedChats.push_back(std::move(chat));
    }

    g_Chats = std::move(loadedChats);
    g_ActiveChatIndex = activeIndex;

    if(g_ActiveChatIndex < 0 ||
        g_ActiveChatIndex >= static_cast<int>(g_Chats.size()))
        g_ActiveChatIndex = 0;

    g_Messages = g_Chats[g_ActiveChatIndex].messages;
}

void CreateNewChat()
{
    if(g_Sending || g_BrowserConnecting)
        return;

    SaveChats();

    g_Messages.clear();
    g_Messages.push_back("AI Agent запущен.");
    g_Messages.push_back("Новый чат. Напишите сообщение.");

    g_Chats.push_back({"Новый чат", g_Messages});
    g_ActiveChatIndex = static_cast<int>(g_Chats.size()) - 1;
    g_ShowHistory = false;

    g_StreamTarget.clear();
    g_StreamDisplayedBytes = 0;
    g_StreamResponseIndex = 0;
    g_StreamAccumulator = 0.0f;
    g_StreamTyping = false;
    g_StreamFinished = false;

    SaveChats();
}

void OpenChat(int index)
{
    if(g_Sending || g_BrowserConnecting)
        return;

    if(index < 0 || index >= static_cast<int>(g_Chats.size()))
        return;

    SaveChats();

    g_ActiveChatIndex = index;
    g_Messages = g_Chats[index].messages;
    g_ShowHistory = false;

    g_StreamTarget.clear();
    g_StreamDisplayedBytes = 0;
    g_StreamResponseIndex = 0;
    g_StreamAccumulator = 0.0f;
    g_StreamTyping = false;
    g_StreamFinished = false;
}

void DeleteChat(int index)
{
    if(g_Sending || g_BrowserConnecting)
        return;

    if(index < 0 || index >= static_cast<int>(g_Chats.size()))
        return;

    // Не даём удалить последний оставшийся чат
    if(g_Chats.size() <= 1)
    {
        // Просто очищаем текущий
        g_Messages.clear();
        g_Messages.push_back("AI Agent запущен.");
        g_Messages.push_back("Чат очищен.");
        g_Chats[0].messages = g_Messages;
        g_Chats[0].title = "Новый чат";
        g_ActiveChatIndex = 0;
        SaveChats();
        return;
    }

    g_Chats.erase(g_Chats.begin() + index);

    if(g_ActiveChatIndex == index)
    {
        // Если удалили активный чат — переключаемся на последний
        g_ActiveChatIndex = static_cast<int>(g_Chats.size()) - 1;
        g_Messages = g_Chats[g_ActiveChatIndex].messages;
    }
    else if(g_ActiveChatIndex > index)
    {
        // Сдвигаем индекс активного чата
        --g_ActiveChatIndex;
    }

    SaveChats();
}
// Вызывать под g_BrowserMutex. Берёт только сообщения с индексом меньше cutoff.
static std::string CollectHistory(size_t cutoff)
{
    std::string history;

    for(size_t i = 0; i < g_Messages.size() && i < cutoff; ++i)
    {
        const std::string &message = g_Messages[i];

        if(message.rfind("Вы: ", 0) != 0 && message.rfind("AI: ", 0) != 0)
            continue;

        std::string text = StripMarkers(message);

        // обезвреживаем теги из старых ответов, чтобы они не выполнились повторно
        ReplaceAll(text, "[[TOOL:", "[TOOL:");
        ReplaceAll(text, "[[DONE]]", "[DONE]");

        if(!history.empty())
            history += "\n";

        history += text;
    }

    return history;
}

static bool WriteHistoryFile(
    const std::string &history,
    std::string &filePath
)
{
    wchar_t tempPath[MAX_PATH] = {};

    DWORD length = GetTempPathW(MAX_PATH, tempPath);

    if(length == 0 || length >= MAX_PATH)
        return false;

    std::wstring widePath = tempPath;
    widePath += L"AIAgent_chat_history_";
    widePath += std::to_wstring(GetCurrentProcessId());
    widePath += L".txt";

    HANDLE file = CreateFileW(
        widePath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY,
        nullptr
    );

    if(file == INVALID_HANDLE_VALUE)
        return false;

    DWORD written = 0;
    bool success = true;

    const char bom[] = "\xEF\xBB\xBF";

    if(!WriteFile(file, bom, 3, &written, nullptr) || written != 3)
        success = false;

    size_t offset = 0;

    while(success && offset < history.size())
    {
        DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(history.size() - offset, 1024 * 1024)
        );

        if(!WriteFile(
            file,
            history.data() + offset,
            chunk,
            &written,
            nullptr
        ) || written != chunk)
        {
            success = false;
            break;
        }

        offset += written;
    }

    CloseHandle(file);

    if(!success)
    {
        DeleteFileW(widePath.c_str());
        return false;
    }

    int utf8Length = WideCharToMultiByte(
        CP_UTF8,
        0,
        widePath.c_str(),
        -1,
        nullptr,
        0,
        nullptr,
        nullptr
    );

    if(utf8Length <= 1)
    {
        DeleteFileW(widePath.c_str());
        return false;
    }

    filePath.resize(utf8Length - 1);

    WideCharToMultiByte(
        CP_UTF8,
        0,
        widePath.c_str(),
        -1,
        filePath.data(),
        utf8Length,
        nullptr,
        nullptr
    );

    return true;
}
void UpdateChatTitle(const std::string &prompt)
{
    if(g_ActiveChatIndex < 0 ||
        g_ActiveChatIndex >= static_cast<int>(g_Chats.size()))
        return;

    if(g_Chats[g_ActiveChatIndex].title != "Новый чат")
        return;

    std::string title = prompt;

    if(title.size() > 40)
    {
        title.resize(40);

        while(!title.empty() &&
            (static_cast<unsigned char>(title.back()) & 0xC0) == 0x80)
            title.pop_back();

        if(!title.empty() &&
            static_cast<unsigned char>(title.back()) >= 0xC0)
            title.pop_back();

        title += "...";
    }

    g_Chats[g_ActiveChatIndex].title = title;
}

const char *kMapScript = R"JS(
(async () => {
    const imgs = [...document.querySelectorAll('[data-test-id="mtc"] img')]
        .filter(img => img.complete && img.naturalWidth > 0);

    if(!imgs.length)
        return "ERROR: Тайлы карты не найдены";

    await Promise.all(imgs.map(img => img.decode().catch(() => {})));

    const tiles = imgs.map(img => {
        const r = img.getBoundingClientRect();

        return {
            img,
            x: r.left,
            y: r.top,
            width: r.width,
            height: r.height
        };
    });

    const minX = Math.min(...tiles.map(t => t.x));
    const minY = Math.min(...tiles.map(t => t.y));
    const maxX = Math.max(...tiles.map(t => t.x + t.width));
    const maxY = Math.max(...tiles.map(t => t.y + t.height));

    const scale = Math.max(...tiles.map(
        t => t.img.naturalWidth / t.width
    ));

    const canvas = document.createElement("canvas");
    canvas.width = Math.ceil((maxX - minX) * scale);
    canvas.height = Math.ceil((maxY - minY) * scale);

    if(canvas.width > 16000 || canvas.height > 16000)
        return "ERROR: Слишком большой размер карты";

    const ctx = canvas.getContext("2d");

    for(const t of tiles) {
        ctx.drawImage(
            t.img,
            (t.x - minX) * scale,
            (t.y - minY) * scale,
            t.width * scale,
            t.height * scale
        );
    }

    return canvas.toDataURL("image/png");
})()
)JS";


static std::vector<uint8_t> Base64Decode(const std::string &in)
{
    static int8_t table[256];
    static bool init = false;
    if(!init)
    {
        memset(table, -1, sizeof(table));
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for(int i = 0; i < 64; ++i)
            table[(uint8_t)a[i]] = (int8_t)i;
        init = true;
    }

    std::vector<uint8_t> out;
    out.reserve(in.size() * 3 / 4);
    uint32_t val = 0;
    int bits = -8;

    for(unsigned char c : in)
    {
        if(table[c] < 0)
            continue;
        val = (val << 6) | (uint32_t)table[c];
        bits += 6;
        if(bits >= 0)
        {
            out.push_back((uint8_t)((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

struct ImageTex
{
    ID3D11ShaderResourceView *srv = nullptr;
    int w = 0, h = 0;
    bool failed = false;
};

static std::map<std::string, ImageTex> g_ImageCache;

static ImageTex &GetImage(const std::string &path)
{
    ImageTex &t = g_ImageCache[path];
    if(t.srv || t.failed)
        return t;

    int w = 0, h = 0, n = 0;
    unsigned char *rgba = stbi_load(path.c_str(), &w, &h, &n, 4);
    if(!rgba)
    {
        t.failed = true;
        return t;
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sub = {};
    sub.pSysMem = rgba;
    sub.SysMemPitch = w * 4;

    ID3D11Texture2D *tex = nullptr;
    if(SUCCEEDED(g_pd3dDevice->CreateTexture2D(&desc, &sub, &tex)))
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = desc.Format;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;

        if(SUCCEEDED(g_pd3dDevice->CreateShaderResourceView(tex, &sv, &t.srv)))
        {
            t.w = w;
            t.h = h;
        }
        tex->Release();
    }

    stbi_image_free(rgba);
    if(!t.srv)
        t.failed = true;
    return t;
}

static void ReleaseImages()
{
    for(auto &kv : g_ImageCache)
        if(kv.second.srv)
            kv.second.srv->Release();
    g_ImageCache.clear();
}

static std::thread g_MapThread;
static std::atomic<bool> g_MapBusy = false;



static void FetchMapAndPost()
{
    BrowserTarget target;
    bool hasTarget;

    {
        std::lock_guard<std::mutex> lock(g_BrowserMutex);
        target = g_GoogleTarget;
        hasTarget = g_HasGoogleTarget;
    }

    auto post = [](const std::string &s)
    {
        std::lock_guard<std::mutex> lock(g_BrowserMutex);
        g_Messages.push_back(s);
    };

    if(!hasTarget)
    {
        post("Инструмент: карта — браузер не подключён");
        return;
    }

    std::string imageData;

    if(!g_GoogleAI.EvaluateJs(target, kMapScript, imageData))
    {
        post("Инструмент: карта — " + g_GoogleAI.GetLastError());
        return;
    }

    if(imageData.rfind("ERROR:", 0) == 0)
    {
        post("Инструмент: карта — " + imageData);
        return;
    }

    const std::string prefix = "data:image/png;base64,";

    if(imageData.rfind(prefix, 0) != 0)
    {
        post("Инструмент: некорректный формат изображения");
        return;
    }

    std::string base64 = imageData.substr(prefix.size());
    std::vector<uint8_t> png = Base64Decode(base64);

    if(png.size() < 8 ||
        png[0] != 0x89 ||
        png[1] != 0x50 ||
        png[2] != 0x4E ||
        png[3] != 0x47)
    {
        post("Инструмент: получен некорректный PNG");
        return;
    }

    CreateDirectoryA("maps", nullptr);

    std::string path =
        "maps/map_" + std::to_string(GetTickCount64()) + ".png";

    std::ofstream f(path, std::ios::binary);

    if(!f.is_open())
    {
        post("Инструмент: не удалось сохранить карту");
        return;
    }

    f.write(
        reinterpret_cast<const char *>(png.data()),
        static_cast<std::streamsize>(png.size())
    );

    f.close();

    if(!f)
    {
        post("Инструмент: ошибка записи PNG");
        return;
    }

    post("[[IMG:" + path + "]]");
    SaveChats();
}

static bool ContainsMapLink(const std::string &text)
{
    return
        text.find("google.com/maps") != std::string::npos ||
        text.find("maps.google.com") != std::string::npos ||
        text.find("maps.app.goo.gl") != std::string::npos ||
        text.find("goo.gl/maps") != std::string::npos;
}

bool TryExecuteToolCommand(const std::string& text)
{

    // [[TOOL:map]]
    if (text.find("[[TOOL:map]]") != std::string::npos)
    {
        FetchMapAndPost();
        return true;
    }

    // [[TOOL:screenshot]]
    if (text.find("[[TOOL:screenshot]]") != std::string::npos)
    {
        Screenshot shot = ScreenCapture::CapturePrimary();
        if (shot.success)
        {
            std::string filename = "agent_screenshot.bmp";
            ScreenCapture::SaveToPng(shot, filename);

            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_Messages.push_back("Инструмент: скриншот сделан -> " + filename +
                " (" + std::to_string(shot.width) + "x" + std::to_string(shot.height) + ")");
        }
        else
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_Messages.push_back("Инструмент: ошибка скриншота — " + shot.error);
        }
        return true;
    }

    // [[TOOL:click x=123 y=456]]
    {
        size_t pos = text.find("[[TOOL:click");
        if (pos != std::string::npos)
        {
            int x = 0, y = 0;
            if (sscanf_s(text.c_str() + pos, "[[TOOL:click x=%d y=%d]]", &x, &y) == 2)
            {
                InputController::MoveTo(x, y);
                Sleep(100);
                InputController::LeftClick();

                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                g_Messages.push_back("Инструмент: клик по " + std::to_string(x) + "," + std::to_string(y));
                return true;
            }
        }
    }

    // [[TOOL:rightclick x=123 y=456]]
    {
        size_t pos = text.find("[[TOOL:rightclick");
        if (pos != std::string::npos)
        {
            int x = 0, y = 0;
            if (sscanf_s(text.c_str() + pos, "[[TOOL:rightclick x=%d y=%d]]", &x, &y) == 2)
            {
                InputController::MoveTo(x, y);
                Sleep(100);
                InputController::RightClick();

                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                g_Messages.push_back("Инструмент: правый клик по " + std::to_string(x) + "," + std::to_string(y));
                return true;
            }
        }
    }

    // [[TOOL:type text=привет мир]]
    {
        const char* prefix = "[[TOOL:type text=";
        size_t pos = text.find(prefix);
        if (pos != std::string::npos)
        {
            size_t start = pos + strlen(prefix);
            size_t end = text.find("]]", start);
            if (end != std::string::npos)
            {
                std::string typed = text.substr(start, end - start);
                InputController::TypeText(typed);

                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                g_Messages.push_back("Инструмент: введён текст \"" + typed + "\"");
                return true;
            }
        }
    }

    // [[TOOL:key enter]] / [[TOOL:key ctrl+c]] и т.д.
    {
        size_t pos = text.find("[[TOOL:key ");
        if (pos != std::string::npos)
        {
            size_t start = pos + 11;
            size_t end = text.find("]]", start);
            if (end != std::string::npos)
            {
                std::string keyName = text.substr(start, end - start);

                if (keyName == "enter")
                    InputController::KeyPress(VK_RETURN);
                else if (keyName == "escape" || keyName == "esc")
                    InputController::KeyPress(VK_ESCAPE);
                else if (keyName == "tab")
                    InputController::KeyPress(VK_TAB);
                else if (keyName == "backspace")
                    InputController::KeyPress(VK_BACK);
                else if (keyName == "ctrl+c")
                    InputController::KeyCombination(VK_CONTROL, 'C');
                else if (keyName == "ctrl+v")
                    InputController::KeyCombination(VK_CONTROL, 'V');
                else if (keyName == "ctrl+a")
                    InputController::KeyCombination(VK_CONTROL, 'A');
                else if (keyName == "ctrl+s")
                    InputController::KeyCombination(VK_CONTROL, 'S');
                else if (keyName == "alt+f4")
                    InputController::KeyCombination(VK_MENU, VK_F4);
                else if (keyName == "win")
                    InputController::KeyPress(VK_LWIN);

                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                g_Messages.push_back("Инструмент: нажата клавиша " + keyName);
                return true;
            }
        }
    }

    return false;
}
// ===================== РЕЖИМ АГЕНТА =====================
static HWND g_Hwnd = nullptr;
static std::atomic<bool> g_AgentStop = false;
static bool g_AgentMode = true;
static bool g_AutoApprove = true;
static bool g_RestoreBrowser = true;   // по умолчанию включено
static bool g_HideBrowser = true;      // прятать браузер за экран
static bool g_AutoMaximize = true;     // разворачивать новые окна
static bool g_ShotGrid = true;         // сетка координат на снимках
static bool g_InstantText = true;      // показывать ответ сразу, без анимации
static bool g_ShowSettings = false;
static std::atomic<int> g_ConfirmState = 0; // 0 нет, 1 ждём, 2 да, 3 нет
static std::string g_ConfirmText;

static const char *kAgentRules =
    "Ты управляешь компьютером пользователя на Windows. "
    "Чтобы действовать, пиши теги в тексте ответа. Теги выполняются буквально, "
    "поэтому не цитируй их в объяснениях. Доступные теги:\n"
    "[[TOOL:ui]] - пронумерованный список кликабельных элементов активного окна\n"
    "[[TOOL:ui scope=screen]] - то же для всех окон на экране\n"
    "[[TOOL:click id=7]], [[TOOL:doubleclick id=7]], [[TOOL:rightclick id=7]] - клик по элементу с номером из списка. "
    "Предпочитай id, а не координаты. Координаты x=.. y=.. тоже допустимы\n"
    "[[TOOL:type text=Привет]] - ввести текст в элемент, который сейчас в фокусе\n"
    "[[TOOL:key enter]] - клавиши: enter, esc, tab, backspace, delete, up, down, left, right, "
    "pageup, pagedown, home, end, ctrl+a, ctrl+c, ctrl+v, ctrl+s, ctrl+z\n"
    "[[TOOL:scroll dy=-3]] - колесо мыши (минус вниз, плюс вверх)\n"
    "[[TOOL:open target=notepad]] - запустить программу, файл или адрес. Новые окна автоматически разворачиваются на весь экран\n"
    "[[TOOL:wait ms=1000]] - подождать\n"
    "[[TOOL:map]] - показать карту из браузера\n"
    "[[TOOL:shot]] - снимок всего экрана; [[TOOL:shot x=100 y=200 w=400 h=300]] - снимок области (координаты экрана); "
    "[[TOOL:zoom r=100]] - увеличенный снимок квадрата вокруг курсора мыши. "
    "Снимок прикладывается к следующему сообщению. На снимках нанесена сетка с подписями реальных "
    "экранных координат, по ней определяй x и y. Используй, когда список элементов пуст "
    "или нужно прочитать или разглядеть что-то на экране. "
    "Если в результате написано, что снимок не приложился, не описывай его\n"
    "[[TOOL:history chars=2000]] - показать последние N символов предыдущей переписки с пользователем в этом чате "
    "(N от 1 до 8192). Прошлые сообщения тебе автоматически не передаются: вызывай это, только если контекст нужен "
    "для ответа, и запрашивай не больше, чем нужно. Всё сообщение целиком, вместе с результатами, не может быть длиннее 8192 символов\n"
    "Работа с файлами и кодом (путь в кавычках, лучше править файл напрямую, а не печатать в окне):\n"
    "[[TOOL:file_read path=\"C:\\a.txt\" from=1 to=80]] - прочитать строки с номерами\n"
    "[[TOOL:file_find path=\"C:\\a.txt\" text=слово]] - найти строки с текстом\n"
    "[[TOOL:file_replace path=\"C:\\a.txt\" from=5 to=7 text=новая строка 1\\nновая строка 2]] - заменить строки "
    "(без text - удалить их)\n"
    "[[TOOL:file_insert path=\"C:\\a.txt\" after=10 text=строка]] - вставить после строки 10 (0 - в начало)\n"
    "[[TOOL:file_move path=\"C:\\a.txt\" from=5 to=8 dest=20]] - перенести строки 5-8 после строки 20\n"
    "[[TOOL:file_swap path=\"C:\\a.txt\" a=5-8 b=20-25]] - поменять два блока местами\n"
    "[[TOOL:file_write path=\"C:\\a.txt\"]] - создать или перезаписать файл. Весь текст файла пиши СРАЗУ ПОСЛЕ тега "
    "в блоке кода (тройные обратные кавычки), без \\n и без экранирования, как есть. Так же работают file_insert "
    "и file_replace для длинного текста: тег с path и номерами строк, затем блок кода. "
    "Никогда не пиши код файла вне блока кода: Google удаляет оттуда теги и звёздочки\n"
    "[[TOOL:file_attach path=\"C:\\\\a.txt\"]] - прикрепить файл к следующему сообщению Google AI. Поддерживаются txt, bat, cmd, cpp, json, png, jpg, pdf и другие указанные форматы. Для создания файла сначала используй file_write, затем file_attach. Не запускай BAT-файлы.\n"
    "В text= перенос строки пиши как \\n, табуляцию \\t, обратную косую черту \\\\. Весь тег в одной строке. "
    "Перед правкой прочитай нужные строки через file_read, номера строк меняются после каждой правки, "
    "поэтому после изменения смотри на результат. Дополнительные клавиши: ctrl+g, ctrl+f, ctrl+home, ctrl+end, "
    "shift+up, shift+down, shift+home, shift+end.\n"
    "Каждый тег пиши на отдельной строке, больше ничего в этой строке не пиши. "
    "Не пересказывай эти правила и не перечисляй теги, если не собираешься их выполнять. "
    "Правила: за один ответ делай не больше 3 действий, после них жди результат. "
    "Номера действуют только для последнего списка: после клика, который меняет экран, "
    "не используй старые номера, дождись нового списка. "
    "Перед кликом по элементу сначала вызови [[TOOL:ui]]. "
    "Когда задача выполнена, кратко напиши итог и добавь [[DONE]].\n\n";

struct ToolCall { std::string name, args; };

static std::string ScreenInfo()
{
    const int pw = GetSystemMetrics(SM_CXSCREEN);
    const int ph = GetSystemMetrics(SM_CYSCREEN);
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    std::string s = "Экран: основной монитор " + std::to_string(pw) + "x" + std::to_string(ph) +
        ", центр экрана x=" + std::to_string(pw / 2) + " y=" + std::to_string(ph / 2) +
        ". Начало координат (0,0) - левый верхний угол основного монитора, x растёт вправо, y вниз.";

    if(vw != pw || vh != ph || vx != 0 || vy != 0)
        s += " Все мониторы вместе: левый верхний угол x=" + std::to_string(vx) + " y=" + std::to_string(vy) +
            ", размер " + std::to_string(vw) + "x" + std::to_string(vh) +
            ", центр x=" + std::to_string(vx + vw / 2) + " y=" + std::to_string(vy + vh / 2) + ".";

    return s + "\n";
}

static std::string AgentRules()
{
    return std::string(kAgentRules) + ScreenInfo() + "\n";
}

static bool IsKnownTool(const std::string &n)
{
    static const char *names[] = {
        "ui", "click", "doubleclick", "rightclick",
        "type", "key", "scroll", "open", "wait", "map", "history", "shot", "zoom",
        "file_read", "file_find", "file_replace", "file_insert", "file_move",
        "file_swap", "file_write", "file_attach"
    };

    for(const char *k : names)
        if(n == k)
            return true;

    return false;
}
static bool IsReadOnlyTool(const std::string &n)
{
    return n == "history" || n == "file_read" || n == "file_find" || n == "file_attach";
}

static bool IsNoGuiTool(const std::string &n)
{
    return IsReadOnlyTool(n) || n == "file_write" || n == "file_replace" ||
        n == "file_insert" || n == "file_move" || n == "file_swap";
}
static std::vector<ToolCall> ParseTools(const std::string &text)
{
    std::vector<ToolCall> out;
    size_t lineStart = 0;

    while(lineStart < text.size() && out.size() < 3)
    {
        size_t lineEnd = text.find('\n', lineStart);
        if(lineEnd == std::string::npos)
            lineEnd = text.size();

        std::string line = text.substr(lineStart, lineEnd - lineStart);

        while(!line.empty() && (line.back() == ' ' || line.back() == '\r'))
            line.pop_back();

        size_t first = line.find_first_not_of(' ');
        if(first != std::string::npos)
            line = line.substr(first);

        if(line.size() >= 9 &&
            line.rfind("[[TOOL:", 0) == 0 &&
            line.compare(line.size() - 2, 2, "]]") == 0)
        {
            std::string body = line.substr(7, line.size() - 9);
            size_t sp = body.find(' ');

            ToolCall c;
            c.name = body.substr(0, sp);
            if(sp != std::string::npos)
                c.args = body.substr(sp + 1);

            if(IsKnownTool(c.name))
                out.push_back(std::move(c));
        }

        lineStart = lineEnd + 1;
    }

    return out;
}
// Разбор с поддержкой блока кода после file_write / file_insert / file_replace
static std::vector<ToolCall> ParseToolsRaw(const std::string &raw)
{
    std::vector<ToolCall> out;
    size_t ls = 0;

    while(ls < raw.size() && out.size() < 3)
    {
        size_t le = raw.find('\n', ls);
        if(le == std::string::npos)
            le = raw.size();

        std::string line = StripMarkers(raw.substr(ls, le - ls));
        size_t next = le + 1;

        while(!line.empty() && (line.back() == ' ' || line.back() == '\r'))
            line.pop_back();

        size_t first = line.find_first_not_of(' ');
        if(first != std::string::npos)
            line = line.substr(first);

        if(line.size() >= 9 && line.rfind("[[TOOL:", 0) == 0 &&
            line.compare(line.size() - 2, 2, "]]") == 0)
        {
            std::string body = line.substr(7, line.size() - 9);
            size_t sp = body.find(' ');

            ToolCall c;
            c.name = body.substr(0, sp);
            if(sp != std::string::npos)
                c.args = body.substr(sp + 1);

            if(IsKnownTool(c.name))
            {
                if(c.name == "file_write" || c.name == "file_insert" || c.name == "file_replace")
                {
                    size_t p = next;
                    while(p < raw.size() && (raw[p] == '\n' || raw[p] == '\r' || raw[p] == ' '))
                        ++p;

                    if(p + 3 <= raw.size() && raw.compare(p, 3, MARK_CODE) == 0)
                    {
                        size_t close = raw.find(MARK_CODE, p + 3);

                        if(close != std::string::npos)
                        {
                            std::string code = raw.substr(p + 3, close - p - 3);

                            while(!code.empty() && (code.front() == '\n' || code.front() == '\r'))
                                code.erase(0, 1);

                            std::string esc;      // \ -> \\, чтобы Unescape не портил код
                            for(char ch : code)
                            {
                                if(ch == '\\') esc += "\\\\";
                                else if(ch != '\r') esc += ch;
                            }

                            c.args += " text=" + esc;
                            next = close + 3;
                        }
                    }
                }

                out.push_back(std::move(c));
            }
        }

        ls = next;
    }

    return out;
}
static std::string Utf8(const wchar_t *w)
{
    if(!w || !*w) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(n - 1);
    return s;
}

static std::mutex g_UiMutex;
static std::vector<POINT> g_UiPoints; // центр элемента с номером i+1

static const char *UiLabel(CONTROLTYPEID t)
{
    switch(t)
    {
    case UIA_ButtonControlTypeId:      return "кнопка";
    case UIA_SplitButtonControlTypeId: return "кнопка";
    case UIA_EditControlTypeId:        return "поле ввода";
    case UIA_HyperlinkControlTypeId:   return "ссылка";
    case UIA_MenuItemControlTypeId:    return "пункт меню";
    case UIA_TabItemControlTypeId:     return "вкладка";
    case UIA_ListItemControlTypeId:    return "элемент списка";
    case UIA_TreeItemControlTypeId:    return "элемент дерева";
    case UIA_CheckBoxControlTypeId:    return "флажок";
    case UIA_RadioButtonControlTypeId: return "переключатель";
    case UIA_ComboBoxControlTypeId:    return "выпадающий список";
    case UIA_DocumentControlTypeId:    return "документ";
    }
    return nullptr;
}

static void DumpElements(IUIAutomationElement *root, IUIAutomationCondition *cond,
                         std::string &out, std::vector<POINT> &pts, int maxItems)
{
    IUIAutomationElementArray *arr = nullptr;
    if(FAILED(root->FindAll(TreeScope_Descendants, cond, &arr)) || !arr)
        return;

    const int sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    int n = 0;
    arr->get_Length(&n);

    for(int i = 0; i < n && static_cast<int>(pts.size()) < maxItems; ++i)
    {
        IUIAutomationElement *el = nullptr;
        if(FAILED(arr->GetElement(i, &el)) || !el)
            continue;

        BOOL off = FALSE;
        CONTROLTYPEID type = 0;
        RECT r = {};
        BSTR name = nullptr;

        el->get_CurrentIsOffscreen(&off);
        el->get_CurrentControlType(&type);
        el->get_CurrentBoundingRectangle(&r);
        el->get_CurrentName(&name);

        const char *label = UiLabel(type);
        const int cx = (r.left + r.right) / 2;
        const int cy = (r.top + r.bottom) / 2;

        const bool inScreen = cx >= sx && cx < sx + sw && cy >= sy && cy < sy + sh;
        const bool hasName = name && *name;
        const bool nameless_ok = (type == UIA_EditControlTypeId || type == UIA_DocumentControlTypeId);

        if(label && !off && inScreen && r.right > r.left && r.bottom > r.top &&
            (hasName || nameless_ok))
        {
            std::wstring ws = hasName ? std::wstring(name) : L"(без названия)";

            for(wchar_t &ch : ws)
                if(ch == L'\n' || ch == L'\r' || ch == L'"')
                    ch = L' ';

            if(ws.size() > 60)
                ws.resize(60);

            pts.push_back({ cx, cy });

            out += "[" + std::to_string(pts.size()) + "] " + label + " \"" +
                Utf8(ws.c_str()) + "\" x=" + std::to_string(cx) +
                " y=" + std::to_string(cy) + "\n";
        }

        if(name) SysFreeString(name);
        el->Release();
    }

    arr->Release();
}

// Текстовое "зрение": кликабельные элементы активного окна или всего экрана
static std::string DumpForegroundUi(bool wholeScreen = false, int maxItems = 100)
{
    HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string out;
    std::vector<POINT> pts;

    IUIAutomation *uia = nullptr;
    IUIAutomationCondition *cond = nullptr;

    do
    {
        if(FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr,
            CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), (void **)&uia)))
        { out = "UI Automation недоступен"; break; }

        uia->CreateTrueCondition(&cond);

        if(!wholeScreen)
        {
            HWND fg = GetForegroundWindow();
            IUIAutomationElement *root = nullptr;

            if(!fg || FAILED(uia->ElementFromHandle(fg, &root)) || !root)
            { out = "Нет активного окна"; break; }

            wchar_t title[256] = {};
            GetWindowTextW(fg, title, 256);
            out = "Активное окно: " + Utf8(title) + "\n";

            DumpElements(root, cond, out, pts, maxItems);
            root->Release();
        }
        else
        {
            IUIAutomationElement *desktop = nullptr;
            IUIAutomationElementArray *wins = nullptr;

            if(FAILED(uia->GetRootElement(&desktop)) || !desktop ||
                FAILED(desktop->FindAll(TreeScope_Children, cond, &wins)) || !wins)
            {
                if(desktop) desktop->Release();
                out = "Не удалось получить список окон";
                break;
            }

            out = "Окна на экране (верхние первыми):\n";
            int wn = 0;
            wins->get_Length(&wn);

            for(int w = 0; w < wn && static_cast<int>(pts.size()) < maxItems; ++w)
            {
                IUIAutomationElement *win = nullptr;
                if(FAILED(wins->GetElement(w, &win)) || !win)
                    continue;

                BOOL off = FALSE;
                RECT r = {};
                BSTR name = nullptr;
                win->get_CurrentIsOffscreen(&off);
                win->get_CurrentBoundingRectangle(&r);
                win->get_CurrentName(&name);

                if(!off && r.right - r.left > 50 && r.bottom - r.top > 50)
                {
                    out += "Окно: " + Utf8(name) + "\n";
                    DumpElements(win, cond, out, pts, maxItems);
                }

                if(name) SysFreeString(name);
                win->Release();
            }

            wins->Release();
            desktop->Release();
        }

        if(pts.empty())
            out += "(кликабельных элементов не найдено, окно может не поддерживать UI Automation)\n";
    } while(false);

    if(cond) cond->Release();
    if(uia) uia->Release();
    if(SUCCEEDED(init)) CoUninitialize();

    {
        std::lock_guard<std::mutex> lock(g_UiMutex);
        g_UiPoints = pts;
    }

    return out;
}

static std::string DumpForegroundUiSafe(bool wholeScreen = false)
{
    auto result = std::make_shared<std::string>();
    auto done = std::make_shared<std::atomic<bool>>(false);

    std::thread([result, done, wholeScreen]()
    {
        *result = DumpForegroundUi(wholeScreen);
        done->store(true);
    }).detach();

    for(int i = 0; i < 80 && !done->load(); ++i)
        Sleep(100);

    if(!done->load())
        return "(список элементов не получен за 8 секунд, окно слишком сложное. "
               "Используй клавиши [[TOOL:key ...]] вместо кликов)";

    return *result;
}
// Координаты по номеру из последнего списка
static bool ResolveId(const std::string &args, int &x, int &y, bool &isId)
{
    int id = 0;
    isId = (args.rfind("id=", 0) == 0);

    if(!isId || sscanf_s(args.c_str(), "id=%d", &id) != 1)
        return false;

    std::lock_guard<std::mutex> lock(g_UiMutex);

    if(id < 1 || id > static_cast<int>(g_UiPoints.size()))
        return false;

    x = g_UiPoints[id - 1].x;
    y = g_UiPoints[id - 1].y;
    return true;
}
static bool PressKey(const std::string &k)
{
    if(k == "enter") InputController::KeyPress(VK_RETURN);
    else if(k == "esc" || k == "escape") InputController::KeyPress(VK_ESCAPE);
    else if(k == "tab") InputController::KeyPress(VK_TAB);
    else if(k == "backspace") InputController::KeyPress(VK_BACK);
    else if(k == "delete") InputController::KeyPress(VK_DELETE);
    else if(k == "up") InputController::KeyPress(VK_UP);
    else if(k == "down") InputController::KeyPress(VK_DOWN);
    else if(k == "left") InputController::KeyPress(VK_LEFT);
    else if(k == "right") InputController::KeyPress(VK_RIGHT);
    else if(k == "pageup") InputController::KeyPress(VK_PRIOR);
    else if(k == "pagedown") InputController::KeyPress(VK_NEXT);
    else if(k == "home") InputController::KeyPress(VK_HOME);
    else if(k == "end") InputController::KeyPress(VK_END);
    else if(k.size() == 6 && k.rfind("ctrl+", 0) == 0 && std::string("acvszx").find(k[5]) != std::string::npos)
        InputController::KeyCombination(VK_CONTROL, static_cast<WORD>(toupper(k[5])));
    else if(k == "ctrl+g") InputController::KeyCombination(VK_CONTROL, 'G');
    else if(k == "ctrl+f") InputController::KeyCombination(VK_CONTROL, 'F');
    else if(k == "ctrl+home") InputController::KeyCombination(VK_CONTROL, VK_HOME);
    else if(k == "ctrl+end") InputController::KeyCombination(VK_CONTROL, VK_END);
    else if(k == "shift+up") InputController::KeyCombination(VK_SHIFT, VK_UP);
    else if(k == "shift+down") InputController::KeyCombination(VK_SHIFT, VK_DOWN);
    else if(k == "shift+home") InputController::KeyCombination(VK_SHIFT, VK_HOME);
    else if(k == "shift+end") InputController::KeyCombination(VK_SHIFT, VK_END);
    else
        return false; // alt+f4, win и прочее намеренно запрещены
    return true;
}
static void PostLog(const std::string &s);
static void SetStage(const std::string &s)
{
    std::lock_guard<std::mutex> lock(g_BrowserMutex);
    g_BrowserStatus = s;
}
// возвращает "число ответов|есть ли поле ввода"
static bool PingTab(const BrowserTarget &t, std::string &info)
{
    return g_GoogleAI.EvaluateJs(t,
        "document.querySelectorAll('.CKgc1d .pWvJNd .mZJni').length + '|' + "
        "(document.querySelector('textarea.ITIRGe') ? 1 : 0)", info);
}

static void RefreshTarget(BrowserTarget &target)
{
    for(const BrowserTarget &t : g_GoogleAI.GetTabs())
        if(t.id == target.id)
        {
            target = t;
            return;
        }
}

static bool ReopenAiMode(BrowserTarget &target)
{
    std::string r;
    g_GoogleAI.EvaluateJs(target,
        "(()=>{location.href='https://www.google.com/';return 'ok';})()", r);

    // ждём, пока откроется именно главная Google
    for(int i = 0; i < 20; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        RefreshTarget(target);

        std::string p;
        if(g_GoogleAI.EvaluateJs(target, "location.pathname", p) && p == "/")
            break;
    }

    for(int attempt = 0; attempt < 3; ++attempt)
    {
        std::string res;
        if(g_GoogleAI.OpenAiMode(target, res))
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        RefreshTarget(target);
    }

    for(int i = 0; i < 60; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        RefreshTarget(target);

        std::string e;
        if(g_GoogleAI.EvaluateJs(target,
            "document.querySelector('textarea.ITIRGe') ? 'yes' : 'no'", e) && e == "yes")
            return true;
    }

    return false;
}

// 0 - вкладки нет, 1 - всё в порядке, 2 - страница пересоздана
static int EnsureGoogleTab(BrowserTarget &target, bool allowReset)
{
    std::string info;
    bool alive = PingTab(target, info);

    if(!alive)
    {
        for(const BrowserTarget &t : g_GoogleAI.GetTabs())
            if(t.url.find("google.com") != std::string::npos && PingTab(t, info))
            {
                target = t;
                alive = true;
                break;
            }
    }

    if(!alive)
        return 0;

    const int answers = atoi(info.c_str());
    const bool hasEditor = info.size() >= 2 && info.substr(info.size() - 2) == "|1";

    if(hasEditor && !(allowReset && answers >= 25))
        return 1;

    return ReopenAiMode(target) ? 2 : 0;
}
static std::vector<uint8_t> g_PendingShot; // вложение, которое надо приложить к следующему сообщению
static std::string g_PendingName = "screenshot.png";
static std::string g_PendingMime = "image/png";

static std::string Base64Encode(const std::vector<uint8_t> &d)
{
    static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((d.size() + 2) / 3 * 4);
    size_t i = 0;

    for(; i + 2 < d.size(); i += 3)
    {
        uint32_t v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2];
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += t[v & 63];
    }

    if(i + 1 == d.size())
    {
        uint32_t v = d[i] << 16;
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += "==";
    }
    else if(i + 2 == d.size())
    {
        uint32_t v = (d[i] << 16) | (d[i + 1] << 8);
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += '=';
    }

    return out;
}

static void PngWrite(void *ctx, void *data, int size)
{
    auto *v = static_cast<std::vector<uint8_t> *>(ctx);
    v->insert(v->end(), static_cast<uint8_t *>(data), static_cast<uint8_t *>(data) + size);
}
static const uint8_t kDigits[11][5] = {
    {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
    {7,4,7,1,7}, {7,4,7,5,7}, {7,1,1,1,1}, {7,5,7,5,7}, {7,5,7,1,7}, {0,0,7,0,0}
};

static void PutPx(std::vector<uint8_t> &img, int w, int h, int x, int y,
                  uint8_t r, uint8_t g, uint8_t b, float a)
{
    if(x < 0 || y < 0 || x >= w || y >= h)
        return;

    uint8_t *p = &img[(static_cast<size_t>(y) * w + x) * 4];
    p[0] = static_cast<uint8_t>(p[0] * (1 - a) + r * a);
    p[1] = static_cast<uint8_t>(p[1] * (1 - a) + g * a);
    p[2] = static_cast<uint8_t>(p[2] * (1 - a) + b * a);
}

static void DrawLabel(std::vector<uint8_t> &img, int w, int h, int x, int y,
                      const std::string &text, int fs)
{
    const int tw = static_cast<int>(text.size()) * 4 * fs - fs;
    const int th = 5 * fs;
    const int bx = std::max(0, std::min(x, w - tw - 4));
    const int by = std::max(0, std::min(y, h - th - 4));

    for(int yy = by; yy < by + th + 4; ++yy)
        for(int xx = bx; xx < bx + tw + 4; ++xx)
            PutPx(img, w, h, xx, yy, 0, 0, 0, 0.75f);

    for(size_t i = 0; i < text.size(); ++i)
    {
        const int g = text[i] == '-' ? 10 : (text[i] >= '0' && text[i] <= '9' ? text[i] - '0' : -1);

        if(g < 0)
            continue;

        for(int r = 0; r < 5; ++r)
            for(int c = 0; c < 3; ++c)
                if(kDigits[g][r] & (4 >> c))
                    for(int dy = 0; dy < fs; ++dy)
                        for(int dx = 0; dx < fs; ++dx)
                            PutPx(img, w, h,
                                bx + 2 + static_cast<int>(i) * 4 * fs + c * fs + dx,
                                by + 2 + r * fs + dy, 255, 230, 0, 1.0f);
    }
}

// X0,Y0 - экранные координаты левого верхнего угла снимка
static void DrawGrid(std::vector<uint8_t> &img, int ow, int oh, float scale,
                     int X0, int Y0, int cw, int ch)
{
    static const int steps[] = { 10, 20, 25, 50, 100, 200, 250, 500, 1000 };
    const int longSide = std::max(cw, ch);
    int step = 1000;

    for(int s : steps)
        if(longSide / s <= 8) { step = s; break; }

    const int fs = std::max(2, std::min(4, ow / 450));

    auto firstLine = [&](int origin)
    {
        const int m = ((origin % step) + step) % step;
        return m == 0 ? origin : origin + (step - m);
    };

    for(int X = firstLine(X0); X < X0 + cw; X += step)
    {
        const int px = static_cast<int>((X - X0) * scale);

        for(int y = 0; y < oh; ++y)
            PutPx(img, ow, oh, px, y, 255, 230, 0, 0.45f);

        DrawLabel(img, ow, oh, px + 2, 2, std::to_string(X), fs);
        DrawLabel(img, ow, oh, px + 2, oh - 5 * fs - 6, std::to_string(X), fs);
    }

    for(int Y = firstLine(Y0); Y < Y0 + ch; Y += step)
    {
        const int py = static_cast<int>((Y - Y0) * scale);

        for(int x = 0; x < ow; ++x)
            PutPx(img, ow, oh, x, py, 255, 230, 0, 0.45f);

        DrawLabel(img, ow, oh, 2, py + 2, std::to_string(Y), fs);
        DrawLabel(img, ow, oh, ow - 100, py + 2, std::to_string(Y), fs);
    }
}
// Снимок области экрана (координаты виртуального экрана), с масштабированием
static std::string TakeShot(int x, int y, int w, int h)
{
    Screenshot s = ScreenCapture::CapturePrimary();
    if(!s.success)
        return "ошибка скриншота: " + s.error;

    const int sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int sy = GetSystemMetrics(SM_YVIRTUALSCREEN);

    const int x0 = std::max(x - sx, 0);
    const int y0 = std::max(y - sy, 0);
    const int x1 = std::min(x - sx + w, s.width);
    const int y1 = std::min(y - sy + h, s.height);

    if(x1 - x0 < 4 || y1 - y0 < 4)
        return "ошибка: область вне экрана";

    const int cw = x1 - x0;
    const int ch = y1 - y0;

    // не больше 1600 px по длинной стороне, мелкие области увеличиваем до x3
    const float scale = std::min(3.0f, 1600.0f / static_cast<float>(std::max(cw, ch)));
    const int ow = std::max(1, static_cast<int>(cw * scale));
    const int oh = std::max(1, static_cast<int>(ch * scale));

    std::vector<uint8_t> rgba(static_cast<size_t>(ow) * oh * 4);

    for(int oy = 0; oy < oh; ++oy)
    {
        const float fy = std::max(0.0f, std::min((oy + 0.5f) / scale - 0.5f, static_cast<float>(ch - 1)));
        const int iy = static_cast<int>(fy);
        const int iy2 = std::min(iy + 1, ch - 1);
        const float ty = fy - iy;

        for(int ox = 0; ox < ow; ++ox)
        {
            const float fx = std::max(0.0f, std::min((ox + 0.5f) / scale - 0.5f, static_cast<float>(cw - 1)));
            const int ix = static_cast<int>(fx);
            const int ix2 = std::min(ix + 1, cw - 1);
            const float tx = fx - ix;

            const uint8_t *p00 = &s.bgra[(static_cast<size_t>(y0 + iy) * s.width + x0 + ix) * 4];
            const uint8_t *p10 = &s.bgra[(static_cast<size_t>(y0 + iy) * s.width + x0 + ix2) * 4];
            const uint8_t *p01 = &s.bgra[(static_cast<size_t>(y0 + iy2) * s.width + x0 + ix) * 4];
            const uint8_t *p11 = &s.bgra[(static_cast<size_t>(y0 + iy2) * s.width + x0 + ix2) * 4];
            uint8_t *o = &rgba[(static_cast<size_t>(oy) * ow + ox) * 4];

            for(int c = 0; c < 3; ++c) // BGRA -> RGBA
            {
                const float top = p00[2 - c] * (1 - tx) + p10[2 - c] * tx;
                const float bot = p01[2 - c] * (1 - tx) + p11[2 - c] * tx;
                o[c] = static_cast<uint8_t>(top * (1 - ty) + bot * ty + 0.5f);
            }
            o[3] = 255;
        }
    }

    if(g_ShotGrid)
        DrawGrid(rgba, ow, oh, scale, x0 + sx, y0 + sy, cw, ch);

    std::vector<uint8_t> png;
    if(!stbi_write_png_to_func(PngWrite, &png, ow, oh, 4, rgba.data(), ow * 4))
        return "ошибка: не удалось закодировать PNG";

    CreateDirectoryA("shots", nullptr);
    const std::string path = "shots/shot_" + std::to_string(GetTickCount64()) + ".png";

    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char *>(png.data()), static_cast<std::streamsize>(png.size()));
    }

    PostLog("[[IMG:" + path + "]]"); // пользователь видит снимок в чате
    g_PendingShot = std::move(png);
    g_PendingName = "screenshot.png";
    g_PendingMime = "image/png";

    char buf[320];
    snprintf(buf, sizeof(buf),
        "снимок области экрана x=%d y=%d w=%d h=%d, изображение %dx%d. "
        "Точка изображения (px,py) = точка экрана (%d + px/%.3f, %d + py/%.3f)",
        x0 + sx, y0 + sy, cw, ch, ow, oh, x0 + sx, scale, y0 + sy, scale);
    std::string res = buf;

    if(g_ShotGrid)
        res += ". На изображении нанесена сетка: жёлтые числа на линиях - РЕАЛЬНЫЕ экранные координаты "
               "(x подписан сверху и снизу, y слева и справа). Определяй x и y для клика по ближайшим линиям";

    POINT cur = {};
    if(GetCursorPos(&cur))
    {
        const int px = static_cast<int>((cur.x - (x0 + sx)) * scale);
        const int py = static_cast<int>((cur.y - (y0 + sy)) * scale);

        if(px >= 0 && py >= 0 && px < ow && py < oh)
            res += ". Курсор мыши (в красном кольце) на изображении в точке " +
                std::to_string(px) + "," + std::to_string(py);
        else
            res += ". Курсор мыши вне этой области";
    }

    return res;
}

// Вставляет снимок в поле ввода Google (эмуляция вставки из буфера)

static std::string JsonEscape(const std::string &value)
{
    std::string result;

    for(unsigned char c : value)
    {
        if(c == '"' || c == '\\')
        {
            result += '\\';
            result += static_cast<char>(c);
        }
        else if(c == '\n') result += "\\n";
        else if(c == '\r') result += "\\r";
        else if(c == '\t') result += "\\t";
        else if(c < 0x20) result += ' ';
        else result += static_cast<char>(c);
    }

    return result;
}

static std::string AttachShotToGoogle(const BrowserTarget &target)
{
    if(g_PendingShot.empty())
        return "";

    const std::string b64 = Base64Encode(g_PendingShot);
    const std::string name = JsonEscape(g_PendingName);
    const std::string mime = JsonEscape(g_PendingMime);

    const bool isImage =
        g_PendingMime == "image/png" ||
        g_PendingMime == "image/jpeg" ||
        g_PendingMime == "image/gif" ||
        g_PendingMime == "image/webp";

    g_PendingShot.clear();

    std::string script;

    if(isImage)
    {
        script =
            std::string(R"JS((async () => {
                const b64 = ")JS") + b64 + R"JS(";
                const bin = atob(b64);
                const bytes = new Uint8Array(bin.length);
                for(let i = 0; i < bin.length; i++)
                    bytes[i] = bin.charCodeAt(i);

                const file = new File([bytes], ")JS" + name +
                R"JS(", { type: ")JS" + mime + R"JS(" });
                const dt = new DataTransfer();
                dt.items.add(file);

                const editor = document.querySelector('textarea.ITIRGe');
                if(!editor) return "ERROR:NO_EDITOR";

                const before = document.querySelectorAll(
                    'img[src^="blob:"], img[src^="data:image"]').length;

                editor.focus();
                editor.dispatchEvent(new ClipboardEvent("paste", {
                    clipboardData: dt,
                    bubbles: true,
                    cancelable: true
                }));

                await new Promise(r => setTimeout(r, 1500));

                const after = document.querySelectorAll(
                    'img[src^="blob:"], img[src^="data:image"]').length;

                return after > before ? "CONFIRMED" : "UNCONFIRMED";
            })())JS";
    }
    else
    {
        script =
            std::string(R"JS((async () => {
                const b64 = ")JS") + b64 + R"JS(";
                const bin = atob(b64);
                const bytes = new Uint8Array(bin.length);

                for(let i = 0; i < bin.length; i++)
                    bytes[i] = bin.charCodeAt(i);

                const file = new File(
                    [bytes],
                    ")JS" + name + R"JS(",
                    { type: ")JS" + mime + R"JS(" }
                );

                const wait = ms => new Promise(r => setTimeout(r, ms));

                const menuButton = [...document.querySelectorAll("button")]
                    .find(b => b.getAttribute("aria-label") ===
                        "Добавьте файлы, инструменты и выберите модель");

                if(!menuButton)
                    return "ERROR:FILE_MENU_BUTTON_NOT_FOUND";

                menuButton.click();
                await wait(400);

                const item = document.querySelector(
                    '[role="menuitem"][aria-label="Добавить файлы"]'
                );

                const input = item?.querySelector('input[type="file"]');

                if(!input)
                    return "ERROR:FILE_INPUT_NOT_FOUND";

                const dt = new DataTransfer();
                dt.items.add(file);

                input.files = dt.files;

                input.dispatchEvent(new Event("input", {
                    bubbles: true
                }));

                input.dispatchEvent(new Event("change", {
                    bubbles: true
                }));

                await wait(1500);

                if(input.files.length > 0 &&
                    input.files[0].name === file.name)
                    return "CONFIRMED";

                return "UNCONFIRMED";
            })())JS";
    }

    std::string r;

    if(!g_GoogleAI.EvaluateJs(target, script, r))
        return "не удалось приложить файл (" +
            g_GoogleAI.GetLastError() + ")";

    if(r == "CONFIRMED")
        return "файл " + g_PendingName +
            " успешно передан Google AI для следующего сообщения";

    if(r == "UNCONFIRMED")
        return "Google AI не подтвердил приём файла " + g_PendingName;

    return "ошибка прикрепления " + g_PendingName + ": " + r;
}
// ---------- работа с файлами ----------
static std::string ArgValue(const std::string &args, const std::string &key, bool rest = false)
{
    const std::string k = key + "=";
    size_t p = 0;

    while((p = args.find(k, p)) != std::string::npos)
    {
        if(p == 0 || args[p - 1] == ' ')
            break;
        p += k.size();
    }

    if(p == std::string::npos)
        return "";

    p += k.size();

    if(rest)
        return args.substr(p);

    if(p < args.size() && args[p] == '"')
    {
        size_t e = args.find('"', p + 1);
        return args.substr(p + 1, e == std::string::npos ? std::string::npos : e - p - 1);
    }

    size_t e = args.find(' ', p);
    return args.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

// \n - перенос строки, \t - табуляция, \\ - обратная косая черта
static std::string Unescape(const std::string &s)
{
    std::string o;

    for(size_t i = 0; i < s.size(); ++i)
    {
        if(s[i] == '\\' && i + 1 < s.size())
        {
            const char n = s[i + 1];
            if(n == 'n') { o += '\n'; ++i; continue; }
            if(n == 't') { o += '\t'; ++i; continue; }
            if(n == '\\') { o += '\\'; ++i; continue; }
        }
        o += s[i];
    }

    return o;
}

static std::vector<std::string> SplitLines(const std::string &text)
{
    std::vector<std::string> v;
    std::string cur;

    for(char ch : text)
    {
        if(ch == '\n') { v.push_back(cur); cur.clear(); }
        else cur += ch;
    }

    v.push_back(cur);

    if(v.back().empty())
        v.pop_back();

    return v;
}

struct TextFile
{
    std::vector<std::string> lines;
    bool bom = false;
    bool crlf = true;
    bool finalNl = true;
};

static bool LoadTextFile(const std::string &path, TextFile &f, std::string &err)
{
    std::ifstream in(path, std::ios::binary);

    if(!in)
    {
        err = "не удалось открыть файл";
        return false;
    }

    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    if(data.size() > 2 * 1024 * 1024)
    {
        err = "файл больше 2 МБ";
        return false;
    }

    const unsigned char b0 = data.size() > 0 ? static_cast<unsigned char>(data[0]) : 0;
    const unsigned char b1 = data.size() > 1 ? static_cast<unsigned char>(data[1]) : 0;
    const unsigned char b2 = data.size() > 2 ? static_cast<unsigned char>(data[2]) : 0;

    if((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF))
    {
        err = "файл в UTF-16, поддерживается только UTF-8";
        return false;
    }

    f.bom = (b0 == 0xEF && b1 == 0xBB && b2 == 0xBF);

    if(f.bom)
        data.erase(0, 3);

    if(!data.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        data.c_str(), static_cast<int>(data.size()), nullptr, 0) == 0)
    {
        err = "файл не в UTF-8 (возможно ANSI). Пересохраните его в UTF-8";
        return false;
    }

    f.crlf = data.find("\r\n") != std::string::npos;
    f.finalNl = !data.empty() && data.back() == '\n';
    f.lines.clear();

    std::string cur;

    for(char ch : data)
    {
        if(ch == '\n')
        {
            if(!cur.empty() && cur.back() == '\r')
                cur.pop_back();
            f.lines.push_back(cur);
            cur.clear();
        }
        else cur += ch;
    }

    if(!data.empty() && !f.finalNl)
        f.lines.push_back(cur);

    return true;
}

static bool SaveTextFile(const std::string &path, const TextFile &f, std::string &err)
{
    if(GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        CopyFileA(path.c_str(), (path + ".bak").c_str(), FALSE);

    std::ofstream out(path, std::ios::binary);

    if(!out)
    {
        err = "не удалось записать файл (нет доступа или папки не существует). "
              "В C:\\Users\\Public\\Desktop нужны права администратора, используй свою папку Документы "
              "или путь вида C:\\Users\\Имя\\Documents\\файл.html";
        return false;
    }

    if(f.bom)
        out.write("\xEF\xBB\xBF", 3);

    const char *eol = f.crlf ? "\r\n" : "\n";

    for(size_t i = 0; i < f.lines.size(); ++i)
    {
        out << f.lines[i];
        if(i + 1 < f.lines.size() || f.finalNl)
            out << eol;
    }

    return true;
}

static std::string Numbered(const TextFile &f, int from, int to, size_t maxChars)
{
    std::string out;
    from = std::max(from, 1);
    to = std::min(to, static_cast<int>(f.lines.size()));

    for(int i = from; i <= to; ++i)
    {
        std::string row = std::to_string(i) + "| " + f.lines[i - 1] + "\n";

        if(Utf8Count(out) + Utf8Count(row) > maxChars)
        {
            out += "(остальное не поместилось, запроси следующий диапазон)\n";
            break;
        }

        out += row;
    }

    return out;
}

static bool ParseRange(const std::string &s, int &a, int &b)
{
    a = b = 0;
    const int n = sscanf_s(s.c_str(), "%d-%d", &a, &b);

    if(n == 1)
        b = a;

    return n >= 1;
}

static bool EndsWithNoCase(const std::string &s, const char *ext)
{
    const size_t n = strlen(ext);

    if(s.size() < n)
        return false;

    for(size_t i = 0; i < n; ++i)
        if(tolower(static_cast<unsigned char>(s[s.size() - n + i])) != ext[i])
            return false;

    return true;
}

static std::string FileTool(const ToolCall &c, size_t budget)
{
    const std::string path = ArgValue(c.args, "path");

    if(path.empty())
        return "ошибка: нужен path=\"C:\\папка\\файл.txt\"";

    const size_t room = budget > 300 ? budget - 300 : 100;
    std::string err;

    if(c.name == "file_write")
    {
        TextFile f;
        TextFile old;

        if(LoadTextFile(path, old, err))
        {
            f.bom = old.bom;
            f.crlf = old.crlf;
        }

        const std::string newText = ArgValue(c.args, "text", true);

        if(newText.empty())
            return "ошибка: текст не передан, файл НЕ изменён. Блок кода (тройные обратные кавычки) "
                   "должен идти сразу на следующей строке после тега, в этом же ответе. "
                   "Если файл большой, пиши частями: file_write с началом, затем file_insert с продолжением.";

        f.lines = SplitLines(Unescape(newText));

        if(!SaveTextFile(path, f, err))
            return "ошибка: " + err;

        char full[MAX_PATH] = {};
        GetFullPathNameA(path.c_str(), MAX_PATH, full, nullptr);

        return "файл записан: " + std::string(full) + ", строк: " + std::to_string(f.lines.size());
    }


    if(c.name == "file_attach")
    {
        static const char *textExt[] = {
            ".txt", ".bat", ".cmd", ".ps1", ".sh", ".cpp", ".c", ".h", ".hpp", ".cs", ".py",
            ".js", ".ts", ".json", ".xml", ".html", ".css", ".md", ".ini", ".log", ".csv",
            ".yml", ".yaml", ".java", ".lua", ".sql", ".cfg", ".cmake"
        };

        std::string mime;

        for(const char *ext : textExt)
        {
            if(EndsWithNoCase(path, ext))
            {
                mime = "text/plain";
                break;
            }
        }

        struct Bin { const char *ext, *mime; };
        static const Bin bins[] = {
            { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" },
            { ".gif", "image/gif" }, { ".webp", "image/webp" }, { ".pdf", "application/pdf" }
        };

        for(const Bin &b : bins)
            if(mime.empty() && EndsWithNoCase(path, b.ext))
                mime = b.mime;

        if(mime.empty())
            return "ошибка: формат не поддерживается";

        std::ifstream in(path, std::ios::binary);

        if(!in)
            return "ошибка: не удалось открыть файл";

        std::vector<uint8_t> data(
            (std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>()
        );

        if(data.empty() || data.size() > 3 * 1024 * 1024)
            return "ошибка: файл пуст или больше 3 МБ";

        std::string name = path.substr(
            path.find_last_of("\\/") == std::string::npos
                ? 0
                : path.find_last_of("\\/") + 1
        );

        for(char &ch : name)
            if(!isalnum(static_cast<unsigned char>(ch)) &&
                ch != '.' && ch != '_' && ch != '-')
                ch = '_';

        g_PendingShot = std::move(data);
        g_PendingName = name;
        g_PendingMime = mime;

        return "файл " + name + " будет прикреплён к следующему сообщению";
    }


    TextFile f;

    if(!LoadTextFile(path, f, err))
        return "ошибка: " + err;

    const int total = static_cast<int>(f.lines.size());

    if(c.name == "file_read")
    {
        int from = std::max(1, atoi(ArgValue(c.args, "from").c_str()));
        int to = atoi(ArgValue(c.args, "to").c_str());

        if(to < from)
            to = from + 79;

        to = std::min(to, total);

        return "файл " + std::to_string(total) + " строк, показаны " +
            std::to_string(from) + "-" + std::to_string(to) + ":\n" + Numbered(f, from, to, room);
    }

    if(c.name == "file_find")
    {
        const std::string needle = Unescape(ArgValue(c.args, "text", true));

        if(needle.empty())
            return "ошибка: нужен text=...";

        std::string out;
        int found = 0;

        for(int i = 0; i < total && found < 40; ++i)
            if(f.lines[i].find(needle) != std::string::npos)
            {
                out += std::to_string(i + 1) + "| " + f.lines[i] + "\n";
                ++found;
            }

        return found ? "найдено строк: " + std::to_string(found) + "\n" + out : "ничего не найдено";
    }

    std::string summary;
    int showFrom = 1, showTo = 1;

    if(c.name == "file_replace")
    {
        const int from = atoi(ArgValue(c.args, "from").c_str());
        int to = atoi(ArgValue(c.args, "to").c_str());

        if(to == 0 && ArgValue(c.args, "to").empty())
            to = from;

        if(from < 1 || to < from || to > total)
            return "ошибка: неверные from/to, в файле " + std::to_string(total) + " строк";

        std::vector<std::string> add = SplitLines(Unescape(ArgValue(c.args, "text", true)));

        f.lines.erase(f.lines.begin() + (from - 1), f.lines.begin() + to);
        f.lines.insert(f.lines.begin() + (from - 1), add.begin(), add.end());

        summary = "заменены строки " + std::to_string(from) + "-" + std::to_string(to);
        showFrom = from - 2;
        showTo = from + static_cast<int>(add.size()) + 1;
    }
    else if(c.name == "file_insert")
    {
        const int after = atoi(ArgValue(c.args, "after").c_str());

        if(after < 0 || after > total)
            return "ошибка: after от 0 до " + std::to_string(total);

        std::vector<std::string> add = SplitLines(Unescape(ArgValue(c.args, "text", true)));
        f.lines.insert(f.lines.begin() + after, add.begin(), add.end());

        summary = "вставлено строк: " + std::to_string(add.size());
        showFrom = after - 1;
        showTo = after + static_cast<int>(add.size()) + 2;
    }
    else if(c.name == "file_move")
    {
        const int from = atoi(ArgValue(c.args, "from").c_str());
        const int to = atoi(ArgValue(c.args, "to").c_str());
        const int dest = atoi(ArgValue(c.args, "dest").c_str());

        if(from < 1 || to < from || to > total || dest < 0 || dest > total ||
            (dest >= from - 1 && dest <= to))
            return "ошибка: dest должен быть вне диапазона from-to (в файле " +
                std::to_string(total) + " строк)";

        const int cnt = to - from + 1;
        std::vector<std::string> block(f.lines.begin() + (from - 1), f.lines.begin() + to);

        f.lines.erase(f.lines.begin() + (from - 1), f.lines.begin() + to);

        const int idx = dest > to ? dest - cnt : dest;
        f.lines.insert(f.lines.begin() + idx, block.begin(), block.end());

        summary = "строки " + std::to_string(from) + "-" + std::to_string(to) +
            " перенесены после строки " + std::to_string(dest);
        showFrom = idx - 1;
        showTo = idx + cnt + 2;
    }
    else if(c.name == "file_swap")
    {
        int a1, a2, b1, b2;

        if(!ParseRange(ArgValue(c.args, "a"), a1, a2) || !ParseRange(ArgValue(c.args, "b"), b1, b2))
            return "ошибка: нужно a=5-8 b=20-25";

        if(a1 > b1) { std::swap(a1, b1); std::swap(a2, b2); }

        if(a1 < 1 || a2 < a1 || b2 < b1 || b2 > total || a2 >= b1)
            return "ошибка: диапазоны должны быть в файле и не пересекаться";

        std::vector<std::string> out(f.lines.begin(), f.lines.begin() + (a1 - 1));
        out.insert(out.end(), f.lines.begin() + (b1 - 1), f.lines.begin() + b2);
        out.insert(out.end(), f.lines.begin() + a2, f.lines.begin() + (b1 - 1));
        out.insert(out.end(), f.lines.begin() + (a1 - 1), f.lines.begin() + a2);
        out.insert(out.end(), f.lines.begin() + b2, f.lines.end());
        f.lines = std::move(out);

        summary = "блоки " + std::to_string(a1) + "-" + std::to_string(a2) + " и " +
            std::to_string(b1) + "-" + std::to_string(b2) + " поменяны местами";
        showFrom = a1 - 1;
        showTo = b2 + 1;
    }
    else
        return "ошибка: неизвестная операция " + c.name;

    if(!SaveTextFile(path, f, err))
        return "ошибка: " + err;

    return summary + ". Теперь в файле " + std::to_string(f.lines.size()) +
        " строк. Резервная копия: " + path + ".bak\n" +
        Numbered(f, showFrom, std::min(showTo, showFrom + 40), room);
}
static std::string ExecuteTool(const ToolCall &c, size_t budget = kMaxPromptChars)
{
    int x = 0, y = 0;

    if(c.name == "ui")
        return DumpForegroundUiSafe(c.args.find("screen") != std::string::npos);

    if(c.name == "click" || c.name == "rightclick" || c.name == "doubleclick")
    {
        bool isId = false;

        if(!ResolveId(c.args, x, y, isId))
        {
            if(isId)
                return "ошибка: элемента с таким номером нет, вызови [[TOOL:ui]] заново";

            if(sscanf_s(c.args.c_str(), "x=%d y=%d", &x, &y) != 2)
                return "ошибка: нужен id=N из списка или x=.. y=..";
        }

        InputController::MoveTo(x, y);
        Sleep(120);

        if(c.name == "click") InputController::LeftClick();
        else if(c.name == "rightclick") InputController::RightClick();
        else { InputController::LeftClick(); Sleep(60); InputController::LeftClick(); }

        Sleep(400);
        return c.name + " выполнен: " + std::to_string(x) + "," + std::to_string(y);
    }

    if(c.name == "type")
    {
        std::string t = c.args;
        if(t.rfind("text=", 0) == 0) t = t.substr(5);
        InputController::TypeText(t);
        Sleep(300);
        return "введён текст: " + t;
    }

    if(c.name == "key")
    {
        if(!PressKey(c.args))
            return "ошибка: клавиша не разрешена или неизвестна: " + c.args;
        Sleep(300);
        return "нажата клавиша " + c.args;
    }

    if(c.name == "scroll")
    {
        int dy = 0;
        if(sscanf_s(c.args.c_str(), "dy=%d", &dy) != 1)
            return "ошибка: нужен dy=..";
        mouse_event(MOUSEEVENTF_WHEEL, 0, 0, static_cast<DWORD>(dy * WHEEL_DELTA), 0);
        Sleep(300);
        return "прокрутка " + std::to_string(dy);
    }

    if(c.name == "open")
    {
        std::string t = c.args;
        if(t.rfind("target=", 0) == 0) t = t.substr(7);
        if(t.size() >= 2 && t.front() == '"' && t.back() == '"') t = t.substr(1, t.size() - 2);
        HINSTANCE r = ShellExecuteA(nullptr, "open", t.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        Sleep(1500);
        return (reinterpret_cast<INT_PTR>(r) > 32 ? "запущено: " : "не удалось запустить: ") + t;
    }

    if(c.name == "wait")
    {
        int ms = 1000;
        sscanf_s(c.args.c_str(), "ms=%d", &ms);
        ms = std::max(0, std::min(ms, 10000));
        Sleep(ms);
        return "ожидание " + std::to_string(ms) + " мс";
    }

    if(c.name == "map")
    {
        FetchMapAndPost();
        return "карта показана пользователю";
    }

    if(c.name.rfind("file_", 0) == 0)
        return FileTool(c, budget);

    if(c.name == "shot")
    {
        int sx = 0, sy = 0, sw = 0, sh = 0;

        if(c.args.empty())
            return TakeShot(GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));

        if(sscanf_s(c.args.c_str(), "x=%d y=%d w=%d h=%d", &sx, &sy, &sw, &sh) != 4)
            return "ошибка: нужно x=.. y=.. w=.. h=.. или без параметров для всего экрана";

        return TakeShot(sx, sy, sw, sh);
    }

    if(c.name == "zoom")
    {
        int r = 100;
        sscanf_s(c.args.c_str(), "r=%d", &r);
        r = std::max(20, std::min(r, 400));

        POINT p = {};
        GetCursorPos(&p);

        return "курсор в " + std::to_string(p.x) + "," + std::to_string(p.y) + "; " +
            TakeShot(p.x - r, p.y - r, 2 * r, 2 * r);
    }

    if(c.name == "history")
    {
        int chars = 2000;
        sscanf_s(c.args.c_str(), "chars=%d", &chars);

        // оставляем место под заголовок и остальные результаты
        const size_t room = budget > 150 ? budget - 150 : 1;
        size_t want = chars < 1 ? 1 : static_cast<size_t>(chars);
        want = std::min(want, std::min(room, kMaxPromptChars));

        std::string history;
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            history = CollectHistory(g_HistoryCutoff);
        }

        if(history.empty())
            return "предыдущей переписки в этом чате нет";

        const std::string part = Utf8Last(history, want);

        return "последние " + std::to_string(Utf8Count(part)) + " из " +
            std::to_string(Utf8Count(history)) + " символов предыдущей переписки:\n" + part;
    }

    return "ошибка: неизвестный инструмент " + c.name;
}
static void MaximizeForeground()
{
    HWND fg = GetForegroundWindow();

    if(!fg || fg == g_Hwnd)
        return;

    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);

    if(wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0)
        return;

    RECT r = {};
    GetWindowRect(fg, &r);

    if(r.left <= -30000)
        return; // спрятанный браузер

    const LONG style = GetWindowLongW(fg, GWL_STYLE);

    if((style & WS_CAPTION) == WS_CAPTION && (style & WS_MAXIMIZEBOX))
    {
        if(IsIconic(fg))
            ShowWindow(fg, SW_RESTORE);

        if(!IsZoomed(fg))
            ShowWindow(fg, SW_MAXIMIZE);

        return;
    }

    // диалоги и окна без рамки: только вернуть в пределы экрана
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    const int nx = std::max(vx, std::min(static_cast<int>(r.left), vx + vw - w));
    const int ny = std::max(vy, std::min(static_cast<int>(r.top), vy + vh - h));

    if(nx != r.left || ny != r.top)
        SetWindowPos(fg, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}
static bool EmergencyStop()
{
    return (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
}

static bool AskConfirm(const std::string &text)
{
    if(g_AutoApprove)
        return true;

    {
        std::lock_guard<std::mutex> lock(g_BrowserMutex);
        g_ConfirmText = text;
    }

    g_ConfirmState = 1;

    while(g_ConfirmState == 1 && !g_AgentStop)
        Sleep(100);

    bool ok = (g_ConfirmState == 2);
    g_ConfirmState = 0;
    return ok;
}

static void PostLog(const std::string &s)
{
    std::lock_guard<std::mutex> lock(g_BrowserMutex);
    g_Messages.push_back(s);
}

// Возвращает true, если последний запрос к ИИ прошёл успешно
static bool RunAgent(BrowserTarget target, std::string prompt,
                     const std::string &historyFilePath,
                     size_t responseIndex, std::string &lastAnswer)
{
    const int kMaxSteps = 15;
    bool ok = false;

    g_GoogleAI.restoreBrowser = g_RestoreBrowser;
    g_GoogleAI.hideBrowser = g_HideBrowser;

    for(int step = 0; step < kMaxSteps && !g_AgentStop; ++step)
    {
        std::string answer;

        SetStage("Шаг " + std::to_string(step + 1) + ": проверяю вкладку Google...");

        // после долгого общения вкладка могла "умереть" или уйти из режима ИИ
        {
            const int tab = EnsureGoogleTab(target, step == 0);

            if(tab == 0)
            {
                PostLog("Лог: вкладка Google недоступна. Нажмите «Подключить Google AI».");

                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                if(responseIndex < g_Messages.size())
                    g_Messages[responseIndex] = "AI: Ошибка: вкладка Google недоступна.";
                g_StreamTyping = false;
                lastAnswer = "Ошибка: вкладка Google недоступна";
                ok = false;
                break;
            }

            if(tab == 2)
            {
                PostLog("Лог: страница Google пересоздана, тред ИИ начат заново.");

                if(g_AgentMode && prompt.rfind(kAgentRules, 0) != 0)
                    prompt = AgentRules() + prompt;
            }

            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_GoogleTarget = target;
        }
        if(step == 0 && !historyFilePath.empty())
        {
            SetStage("Прикрепляю историю переписки...");

            if(!g_GoogleAI.AttachFile(target, historyFilePath))
            {
                answer = "Ошибка прикрепления истории: " +
                    g_GoogleAI.GetLastError();

                lastAnswer = answer;

                std::lock_guard<std::mutex> lock(g_BrowserMutex);

                if(responseIndex < g_Messages.size())
                    g_Messages[responseIndex] = "AI: " + answer;

                g_StreamTyping = false;
                ok = false;
                break;
            }

            PostLog("Лог: история переписки прикреплена.");
        }
        SetStage("Шаг " + std::to_string(step + 1) + ": отправляю сообщение в Google AI...");

        ok = g_GoogleAI.SendPrompt(target, prompt, answer,
            [](const std::string &partial)
            {
                std::lock_guard<std::mutex> lock(g_BrowserMutex);
                g_StreamTarget = partial;
                g_StreamTyping = true;
            });

        // сбой отправки: пробуем ещё раз, на этот раз выведя браузер на передний план
        if(!ok)
        {
            const std::string err = g_GoogleAI.GetLastError();

            if(err.find("не подтвердил") != std::string::npos ||
                err.find("Не найдено поле ввода") != std::string::npos ||
                err.find("Не найдена кнопка отправки") != std::string::npos ||
                err.find("не принял") != std::string::npos)
            {
                PostLog("Лог: сообщение не ушло, повторяю с активацией браузера.");

                g_GoogleAI.bringToFront = true;
                ok = g_GoogleAI.SendPrompt(target, prompt, answer,
                    [](const std::string &partial)
                    {
                        std::lock_guard<std::mutex> lock(g_BrowserMutex);
                        g_StreamTarget = partial;
                        g_StreamTyping = true;
                    });
                g_GoogleAI.bringToFront = false;

                if(g_Hwnd && !g_AgentStop)
                    SetForegroundWindow(g_Hwnd); // вернуть фокус клиенту
            }
        }

        if(!ok)
        {
            const std::string e = g_GoogleAI.GetLastError();
            answer = e.rfind("Лимит достигнут", 0) == 0 ? e : "Ошибка: " + e;
        }
        lastAnswer = answer;

        // браузер мог выйти на передний план - возвращаем фокус клиенту
        if(g_RestoreBrowser && g_Hwnd && !IsIconic(g_Hwnd))
            SetForegroundWindow(g_Hwnd);

        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_StreamTarget = answer;
            g_StreamFinished = true;
        }

        // ждём, пока анимация плавно допечатает ответ (запасной предел 30 секунд)
        for(int i = 0; i < 600 && g_StreamTyping && !g_AgentStop; ++i)
            Sleep(50);

        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);

            // принудительно показываем всё, только если анимация не успела
            if(g_StreamTyping && responseIndex < g_Messages.size())
                g_Messages[responseIndex] = "AI: " + answer;

            g_StreamTyping = false;
        }

        if(!ok || !g_AgentMode)
            break;

        std::vector<ToolCall> calls = ParseToolsRaw(answer);

        for(const ToolCall &c : calls)
            if(c.name == "file_write" && c.args.find(" text=") == std::string::npos)
            {
                std::string tail = Utf8Last(answer, 300);
                ReplaceAll(tail, MARK_CODE, "<CODE>");
                PostLog("Лог: у file_write нет блока кода. Конец ответа:\n" + tail);
            }

        if(calls.empty() || answer.find("[[DONE]]") != std::string::npos)
            break;

        // чтение не требует подтверждения, операции с файлами не требуют окон
        bool needConfirm = false;
        bool needGui = false;

        for(const ToolCall &c : calls)
        {
            if(!IsReadOnlyTool(c.name)) needConfirm = true;
            if(!IsNoGuiTool(c.name)) needGui = true;
        }

        const bool readOnly = !needGui;   // дальше означает "окно клиента не сворачивали"

        if(needConfirm)
        {
            std::string summary = "ИИ хочет выполнить:\n";
            for(const ToolCall &c : calls)
                summary += "  " + c.name + " " + c.args + "\n";

            if(!AskConfirm(summary))
            {
                PostLog("Лог: действия отклонены, агент остановлен.");
                break;
            }
        }

        if(needGui)
        {
            // сворачиваем окно агента, чтобы клики и ввод шли в другие окна
            ShowWindow(g_Hwnd, SW_MINIMIZE);
            Sleep(500);

            // если фокус достался спрятанному браузеру, отдаём его окну под ним
            {
                HWND fg = GetForegroundWindow();
                RECT fr = {};

                if(fg && GetWindowRect(fg, &fr) && fr.left <= -30000)
                {
                    for(HWND w = GetWindow(fg, GW_HWNDNEXT); w; w = GetWindow(w, GW_HWNDNEXT))
                    {
                        RECT wr = {};
                        if(IsWindowVisible(w) && !IsIconic(w) && GetWindowTextLengthW(w) > 0 &&
                            GetWindowRect(w, &wr) && wr.left > -30000 && w != g_Hwnd)
                        {
                            SetForegroundWindow(w);
                            Sleep(300);
                            break;
                        }
                    }
                }
            }
        }

        const std::string head = "Текущий запрос пользователя:\nРезультаты инструментов:\n";
        const std::string tail =
            "\nПродолжай задачу. Каждый тег пиши на отдельной строке. "
            "Если задача выполнена, напиши итог и [[DONE]].";

        // всё сообщение вместе не длиннее kMaxPromptChars символов
        // 200 символов в запасе под статус вложения
        long long remaining = static_cast<long long>(kMaxPromptChars) - 200 -
            static_cast<long long>(Utf8Count(head) + Utf8Count(tail));

        std::string results;

        for(const ToolCall &c : calls)
        {
            if(g_AgentStop || EmergencyStop())
            {
                g_AgentStop = true;
                results += "остановлено пользователем\n";
                break;
            }

            const std::string label = "[" + c.name + "] ";
            std::string r = ExecuteTool(c, static_cast<size_t>(std::max(1LL, remaining)));

            const long long allowed = remaining - static_cast<long long>(Utf8Count(label)) - 1;

            if(static_cast<long long>(Utf8Count(r)) > allowed)
            {
                const std::string note =
                    "\n(обрезано: лимит сообщения " + std::to_string(kMaxPromptChars) + " символов)";
                const long long keep =
                    std::max(0LL, allowed - static_cast<long long>(Utf8Count(note)));

                r = Utf8First(r, static_cast<size_t>(keep)) + note;
            }

            results += label + r + "\n";
            remaining -= static_cast<long long>(Utf8Count(label) + Utf8Count(r) + 1);

            PostLog("Инструмент: " + c.name + " " + Utf8First(c.args, 150));
        }

        if(!readOnly)
        {
            if(g_AutoMaximize && !g_AgentStop)
            {
                MaximizeForeground();
                Sleep(400);
            }

            // снимок экрана ПОСЛЕ действий, пока окно агента ещё свёрнуто
            if(!g_AgentStop)
            {
                const std::string title = "\nСостояние экрана:\n";
                const long long room = remaining - static_cast<long long>(Utf8Count(title));

                if(room > 200)
                {
                    std::string screen = DumpForegroundUiSafe();

                    if(static_cast<long long>(Utf8Count(screen)) > room)
                        screen = Utf8First(screen, static_cast<size_t>(room - 40)) +
                            "\n(список обрезан)";

                    results += title + screen;
                }
                else
                {
                    results += title + "(не включён: не хватило места в сообщении)\n";
                }
            }

            ShowWindow(g_Hwnd, SW_RESTORE);
        }

        if(!g_PendingShot.empty() && !g_AgentStop)
            results += "\nИзображение: " + AttachShotToGoogle(target) + "\n";

        if(g_AgentStop)
            break;

        // новое сообщение ИИ для следующего шага
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_Messages.push_back("AI: ");
            responseIndex = g_Messages.size() - 1;
            g_StreamTarget.clear();
            g_StreamDisplayedBytes = 0;
            g_StreamResponseIndex = responseIndex;
            g_StreamAccumulator = 0.0f;
            g_StreamTyping = true;
            g_StreamFinished = false;
        }

        prompt = head + results + tail;
    }

    g_AgentStop = false;
    return ok;
}
void CreateRenderTarget()
{
    ID3D11Texture2D *pBackBuffer = nullptr;

    g_pSwapChain->GetBuffer(
        0,
        IID_PPV_ARGS(&pBackBuffer)
    );

    if(pBackBuffer)
    {
        g_pd3dDevice->CreateRenderTargetView(
            pBackBuffer,
            nullptr,
            &g_mainRenderTargetView
        );

        pBackBuffer->Release();
    }
}

void CleanupRenderTarget()
{
    if(g_mainRenderTargetView)
    {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;

    D3D_FEATURE_LEVEL featureLevel;

    const D3D_FEATURE_LEVEL featureLevelArray[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT result = D3D11CreateDeviceAndSwapChain(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        createDeviceFlags,
        featureLevelArray,
        2,
        D3D11_SDK_VERSION,
        &sd,
        &g_pSwapChain,
        &g_pd3dDevice,
        &featureLevel,
        &g_pd3dDeviceContext
    );

    if(result != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();

    if(g_pSwapChain)
    {
        g_pSwapChain->Release();
        g_pSwapChain = nullptr;
    }

    if(g_pd3dDeviceContext)
    {
        g_pd3dDeviceContext->Release();
        g_pd3dDeviceContext = nullptr;
    }

    if(g_pd3dDevice)
    {
        g_pd3dDevice->Release();
        g_pd3dDevice = nullptr;
    }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam
);

LRESULT WINAPI WndProc(
    HWND hWnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam
)
{
    if(ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch(msg)
    {
    case WM_SIZE:
        if(g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED)
        {
            CleanupRenderTarget();

            g_pSwapChain->ResizeBuffers(
                0,
                (UINT)LOWORD(lParam),
                (UINT)HIWORD(lParam),
                DXGI_FORMAT_UNKNOWN,
                0
            );

            CreateRenderTarget();
        }
        return 0;

    case WM_SYSCOMMAND:
        if((wParam & 0xfff0) == SC_KEYMENU)
            return 0;
        break;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProc(hWnd, msg, wParam, lParam);
}

void ApplyStyle()
{
    ImGuiStyle &style = ImGui::GetStyle();
    ImGuiIO &io = ImGui::GetIO();

    ImFontConfig fontConfig;
    fontConfig.OversampleH = 3;
    fontConfig.OversampleV = 3;

    // Добавляем кириллицу + основные знаки препинания (включая длинное тире)
    static const ImWchar ranges[] = {
        0x0020, 0x00FF,
        0x0400, 0x04FF,
        0x2010, 0x2027,
        0x2030, 0x203A,
        0x2190, 0x21FF, // → ← ↑ ↓ ⇒
        0x258D, 0x258D, // ▍
        0x27A4, 0x27A4, // ➤
        0,
    };

    // Основной шрифт: Segoe UI, если нет - запасной Noto Sans
    g_FontRegular = LoadFontIfExists("C:\\Windows\\Fonts\\segoeui.ttf", fontConfig, ranges);
    if(!g_FontRegular)
        g_FontRegular = io.Fonts->AddFontFromFileTTF(
            "resources/fonts/NotoSans-Regular.ttf", 17.0f, &fontConfig, ranges);

    // символы ▍ и ➤ вливаются в только что добавленный обычный шрифт
    static const ImWchar symbolRanges[] = {
        0x2190, 0x21FF, // стрелки (если нет в основном шрифте)
        0x258D, 0x258D, // ▍
        0x27A4, 0x27A4, // ➤
        0
    };

    ImFontConfig symbolConfig;
    symbolConfig.MergeMode = true;
    symbolConfig.PixelSnapH = true;

    io.Fonts->AddFontFromFileTTF(
        "C:\\Windows\\Fonts\\seguisym.ttf",
        17.0f,
        &symbolConfig,
        symbolRanges
    );

    g_FontBold       = LoadFontIfExists("C:\\Windows\\Fonts\\segoeuib.ttf", fontConfig, ranges);
    g_FontItalic     = LoadFontIfExists("C:\\Windows\\Fonts\\segoeuii.ttf", fontConfig, ranges);
    g_FontBoldItalic = LoadFontIfExists("C:\\Windows\\Fonts\\segoeuiz.ttf", fontConfig, ranges);
    style.WindowRounding = 10.0f;
    style.ChildRounding = 8.0f;
    style.FrameRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 6.0f;

    style.WindowPadding = ImVec2(12, 12);
    style.FramePadding = ImVec2(10, 7);
    style.ItemSpacing = ImVec2(8, 8);

    ImVec4 *colors = style.Colors;

    colors[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.06f, 0.075f, 1.0f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.075f, 0.08f, 0.10f, 1.0f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.13f, 0.16f, 1.0f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.17f, 0.19f, 0.23f, 1.0f);
    colors[ImGuiCol_Button] = ImVec4(0.20f, 0.34f, 0.62f, 1.0f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.25f, 0.42f, 0.76f, 1.0f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.16f, 0.29f, 0.54f, 1.0f);
    colors[ImGuiCol_Header] = ImVec4(0.16f, 0.20f, 0.29f, 1.0f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.35f, 0.58f, 0.95f, 1.0f);
}
void UpdateStreamAnimation()
{
    if(!g_StreamTyping || g_StreamResponseIndex >= g_Messages.size())
        return;

    // ограничиваем скачок после лага кадра
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.05f);

    const size_t total = g_StreamTarget.size();

    if(g_InstantText)
    {
        g_StreamDisplayedBytes = total;
        g_StreamAccumulator = 0.0f;
    }

    // базовая скорость 60 симв/с, но если текст сильно отстаёт - ускоряемся,
    // чтобы догнать примерно за 1.5 секунды
    const size_t backlog = total > g_StreamDisplayedBytes ? total - g_StreamDisplayedBytes : 0;

    // небольшое ускорение при большой очереди, но не больше +240 симв/с
    const float catchUp = std::min(static_cast<float>(backlog) * 0.4f, 240.0f);

    // плавный разгон: начинаем с 25% скорости и выходим на полную за первые ~30 символов
    const float ramp = std::min(1.0f, 0.25f + static_cast<float>(g_StreamDisplayedBytes) / 60.0f);

    const float speed = (60.0f + catchUp) * ramp;

    g_StreamAccumulator += dt * speed;

    // если текст на странице переписался и позиция попала в середину символа
    while(g_StreamDisplayedBytes < total &&
        (static_cast<unsigned char>(g_StreamTarget[g_StreamDisplayedBytes]) & 0xC0) == 0x80)
    {
        ++g_StreamDisplayedBytes;
    }

    while(g_StreamDisplayedBytes < total)
    {
        // метки жирного/курсива (3 байта) показываем бесплатно, без траты скорости
        if(g_StreamTarget.compare(g_StreamDisplayedBytes, 3, MARK_BOLD) == 0 ||
            g_StreamTarget.compare(g_StreamDisplayedBytes, 3, MARK_ITALIC) == 0 ||
            g_StreamTarget.compare(g_StreamDisplayedBytes, 3, MARK_CODE) == 0)
        {
            g_StreamDisplayedBytes += 3;
            continue;
        }

        if(g_StreamAccumulator < 1.0f)
            break;

        unsigned char c = static_cast<unsigned char>(g_StreamTarget[g_StreamDisplayedBytes]);

        size_t charSize = 1;

        if((c & 0xE0) == 0xC0)
            charSize = 2;
        else if((c & 0xF0) == 0xE0)
            charSize = 3;
        else if((c & 0xF8) == 0xF0)
            charSize = 4;

        g_StreamDisplayedBytes += charSize;
        g_StreamAccumulator -= 1.0f;
    }

    if(g_StreamDisplayedBytes > total)
        g_StreamDisplayedBytes = total;

    std::string displayed = "AI: " +
        g_StreamTarget.substr(0, g_StreamDisplayedBytes);

    if(ImGui::GetTime() - static_cast<int>(ImGui::GetTime()) < 0.5)
        displayed += " ▍";

    g_Messages[g_StreamResponseIndex] = displayed;

    if(g_StreamFinished && g_StreamDisplayedBytes >= total)
    {
        g_Messages[g_StreamResponseIndex] = "AI: " + g_StreamTarget;
        g_StreamTyping = false;
    }
}
static ImFont *PickFont(bool bold, bool italic)
{
    ImFont *f = nullptr;

    if(bold && italic) f = g_FontBoldItalic;
    else if(bold)      f = g_FontBold;
    else if(italic)    f = g_FontItalic;

    return f ? f : g_FontRegular;
}

// Рисует текст с метками жирного/курсива и переносом по ширине окна
static void RenderRichText(const std::string &text)
{
    struct Piece { std::string s; bool bold; bool italic; bool green; };

    const float wrapWidth = ImGui::GetContentRegionAvail().x;
    bool bold = false, italic = false;
    bool inCode = false;

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 3));

    size_t pos = 0;

    while(true)
    {
        size_t eol = text.find('\n', pos);
        if(eol == std::string::npos)
            eol = text.size();

        const std::string line = text.substr(pos, eol - pos);

        // строки кода: рисуем как есть, с отступами и другим цветом
        {
            bool lineCode = inCode;
            std::string l = line;
            size_t mp;

            while((mp = l.find(MARK_CODE)) != std::string::npos)
            {
                l.erase(mp, 3);

                if(!inCode) { inCode = true; lineCode = true; }
                else inCode = false;
            }

            if(lineCode)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.72f, 0.88f, 0.72f, 1.0f));
                ImGui::TextUnformatted(l.empty() ? " " : l.c_str());
                ImGui::PopStyleColor();

                if(eol >= text.size())
                    break;

                pos = eol + 1;
                continue;
            }
        }

        // разбиваем строку на кусочки: по смене стиля и после каждого пробела
        std::vector<Piece> pieces;
        std::string cur;

        auto flush = [&]()
        {
            if(!cur.empty())
            {
                pieces.push_back({ cur, bold, italic, false });
                cur.clear();
            }
        };

        for(size_t k = 0; k < line.size();)
        {
            if(line.compare(k, 8, "[[DONE]]") == 0)
            {
                flush();
                pieces.push_back({ "[[DONE]]", bold, italic, true });
                k += 8;
                continue;
            }

            if(line.compare(k, 3, MARK_BOLD) == 0)
            {
                flush();
                bold = !bold;
                k += 3;
                continue;
            }

            if(line.compare(k, 3, MARK_ITALIC) == 0)
            {
                flush();
                italic = !italic;
                k += 3;
                continue;
            }

            cur += line[k];

            if(line[k] == ' ')
                flush();

            ++k;
        }
        flush();

        if(pieces.empty())
        {
            ImGui::Dummy(ImVec2(0, ImGui::GetTextLineHeight()));
        }
        else
        {
            float x = 0.0f;

            for(const Piece &p : pieces)
            {
                ImGui::PushFont(PickFont(p.bold, p.italic));

                if(p.green)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.30f, 0.85f, 0.40f, 1.0f));

                std::string trimmed = p.s;
                while(!trimmed.empty() && trimmed.back() == ' ')
                    trimmed.pop_back();

                const float w = ImGui::CalcTextSize(trimmed.c_str()).x;
                const float full = ImGui::CalcTextSize(p.s.c_str()).x;

                if(x > 0.0f && x + w > wrapWidth)
                    x = 0.0f;               // не влезает - новая строка

                if(x > 0.0f)
                    ImGui::SameLine(0.0f, 0.0f);

                ImGui::TextUnformatted(p.s.c_str());
                x += full;

                if(p.green)
                    ImGui::PopStyleColor();

                ImGui::PopFont();
            }
        }

        if(eol >= text.size())
            break;

        pos = eol + 1;
    }

    ImGui::PopStyleVar();
}
// Круглые кнопки-стрелки поверх области сообщений. Вызывать внутри дочернего окна "Messages".
static void DrawScrollArrows()
{
    if(g_ConfirmState == 1)
        return; // не рисуем поверх окна подтверждения

    const float scrollY = ImGui::GetScrollY();
    const float scrollMax = ImGui::GetScrollMaxY();

    if(scrollMax <= 1.0f)
        return;

    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const float radius = 18.0f;
    const float margin = 14.0f;
    const float cx = wp.x + ws.x - ImGui::GetStyle().ScrollbarSize - margin - radius;

    ImDrawList *dl = ImGui::GetForegroundDrawList();
    const bool windowHovered = ImGui::IsWindowHovered();
    const ImVec2 mouse = ImGui::GetIO().MousePos;

    auto arrow = [&](float cy, bool up) -> bool
    {
        const float dx = mouse.x - cx;
        const float dy = mouse.y - cy;
        const bool hovered = windowHovered && (dx * dx + dy * dy <= radius * radius);

        dl->AddCircleFilled(ImVec2(cx, cy), radius,
            hovered ? IM_COL32(64, 107, 194, 255) : IM_COL32(51, 87, 158, 220));
        dl->AddCircle(ImVec2(cx, cy), radius, IM_COL32(255, 255, 255, 50), 0, 1.5f);

        const float s = 6.0f;
        const float t = up ? -3.0f : 3.0f;
        const ImVec2 a(cx - s, cy - t);
        const ImVec2 b(cx, cy + t);
        const ImVec2 c(cx + s, cy - t);
        dl->AddLine(a, b, IM_COL32(255, 255, 255, 255), 2.5f);
        dl->AddLine(b, c, IM_COL32(255, 255, 255, 255), 2.5f);

        return hovered && ImGui::IsMouseClicked(0);
    };

    if(scrollY > 30.0f && arrow(wp.y + margin + radius, true))
        ImGui::SetScrollY(0.0f);

    if(scrollY < scrollMax - 30.0f && arrow(wp.y + ws.y - margin - radius, false))
        ImGui::SetScrollY(ImGui::GetScrollMaxY());
}
void RenderInterface()
{
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);

    ImGui::Begin(
        "AI Agent",
        nullptr,
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse
    );

    ImGui::BeginChild("Sidebar", ImVec2(210, 0), true);

    ImGui::Text("AI AGENT");
    ImGui::Separator();
    ImGui::Spacing();
    std::vector<std::string> messages;
	ImGui::SetWindowFontScale(1.25f);
	if(ImGui::Button("+ Новый чат", ImVec2(-1, 42)))
	{
		std::lock_guard<std::mutex> lock(g_BrowserMutex);
		CreateNewChat();
	}
	ImGui::Spacing();
	ImGui::TextDisabled("НАВИГАЦИЯ");

	if(ImGui::Button("  Чат", ImVec2(-1, 40)))
		g_ShowHistory = false;

	if(ImGui::Button("  История", ImVec2(-1, 40)))
		g_ShowHistory = true;

	ImGui::Button("  Задачи", ImVec2(-1, 40));
	if(ImGui::Button("  Настройки", ImVec2(-1, 40)))
		g_ShowSettings = true;
	ImGui::SetWindowFontScale(1.0f);

	if(g_ShowHistory)
	{
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextDisabled("ИСТОРИЯ ЧАТОВ");

		std::lock_guard<std::mutex> lock(g_BrowserMutex);

		for(int i = static_cast<int>(g_Chats.size()) - 1; i >= 0; --i)
		{
			std::string label = g_Chats[i].title;

			if(label.empty())
				label = "Новый чат";

			if(i == g_ActiveChatIndex)
				label = "> " + label;

			ImGui::PushID(i);

			// Кнопка открытия чата
			if(ImGui::Button(label.c_str(), ImVec2(-40, 35)))
				OpenChat(i);

			ImGui::SameLine();

			// Кнопка удаления
			if(ImGui::Button("X", ImVec2(30, 35)))
			{
				DeleteChat(i);
			}

			ImGui::PopID();
		}
	}
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("ПОДКЛЮЧЕНИЕ");
	ImGui::SetWindowFontScale(1.25f);
    if(ImGui::Button("Подключить Google AI", ImVec2(-1, 38)))
    {
        if(!g_BrowserConnecting && !g_Sending)
        {
            if(g_BrowserThread.joinable())
                g_BrowserThread.join();

			g_BrowserConnecting = true;
			{
				std::lock_guard<std::mutex> lock(g_BrowserMutex);
				g_BrowserStatus = "Подключаюсь к браузеру...";
				g_RulesSent = false;
				g_BrowserTabsCount = 0;
				g_HasGoogleTarget = false;
			}

            g_BrowserThread = std::thread([]()
            {
                std::string status;
                int tabsCount = 0;
                BrowserTarget target;
                bool hasTarget = false;

                try
                {
                    if(g_GoogleAI.Connect())
                    {
                        std::vector<BrowserTarget> tabs;

                        // после холодного старта страница Google грузится не сразу
                        for(int w = 0; w < 40; ++w)
                        {
                            tabs = g_GoogleAI.GetTabs();

                            bool hasGoogle = false;
                            for(const BrowserTarget &t : tabs)
                                if(t.url.find("google.com") != std::string::npos)
                                    hasGoogle = true;

                            if(hasGoogle)
                                break;

                            // через 5 секунд подталкиваем первую вкладку на Google
                            if(w == 10 && !tabs.empty())
                            {
                                std::string r;
                                g_GoogleAI.EvaluateJs(tabs[0],
                                    "(()=>{location.href='https://www.google.com/';return 'ok';})()", r);
                            }

                            std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        }

                        tabsCount = static_cast<int>(tabs.size());

                        status = "Подключение установлено";
                        bool pageTested = false;

                        for(const BrowserTarget &tab : tabs)
                        {
                            if(tab.url.find("google.com") == std::string::npos)
                                continue;

                            pageTested = true;
                            std::string result;

                            bool opened = false;

                            for(int tryIndex = 0; tryIndex < 3 && !opened; ++tryIndex)
                            {
                                opened = g_GoogleAI.OpenAiMode(tab, result);

                                if(!opened)
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                            }

                            if(opened)
                            {
                                bool tabUpdated = false;

                                if(result == "AI_MODE_OPEN" ||
                                    tab.url.find("udm=50") != std::string::npos)
                                {
                                    std::vector<BrowserTarget> updatedTabs =
                                        g_GoogleAI.GetTabs();

                                    for(const BrowserTarget &updatedTab : updatedTabs)
                                    {
                                        if(updatedTab.id == tab.id)
                                        {
                                            target = updatedTab;
                                            tabUpdated = true;
                                            break;
                                        }
                                    }
                                }
                                else
                                {
                                    for(int attempt = 0; attempt < 40; ++attempt)
                                    {
                                        std::this_thread::sleep_for(
                                            std::chrono::milliseconds(250)
                                        );

                                        std::vector<BrowserTarget> updatedTabs =
                                            g_GoogleAI.GetTabs();

                                        for(const BrowserTarget &updatedTab : updatedTabs)
                                        {
                                            if(updatedTab.id == tab.id &&
                                                updatedTab.url != tab.url)
                                            {
                                                target = updatedTab;
                                                tabUpdated = true;
                                                break;
                                            }
                                        }

                                        if(tabUpdated)
                                            break;
                                    }
                                }

                                if(tabUpdated)
                                {
                                    hasTarget = true;
                                    status = "Подключение к Google AI Mode установлено. Можно отправлять сообщение.";
                                }
                                else
                                {
                                    status = "Не удалось получить актуальную вкладку Google AI Mode.";
                                }
                            }
                            else
                            {
                                status = g_GoogleAI.GetLastError();
                            }

                            break;
                        }

                        if(!pageTested)
                            status = "Не найдена вкладка Google.";
                    }
                    else
                    {
                        status = g_GoogleAI.GetLastError();
                    }
                }
                catch(const std::exception &e)
                {
                    status = std::string("Ошибка: ") + e.what();
                }
                catch(...)
                {
                    status = "Неизвестная ошибка подключения";
                }

                {
                    std::lock_guard<std::mutex> lock(g_BrowserMutex);
                    g_BrowserStatus = status;
                    g_BrowserTabsCount = tabsCount;
                    g_GoogleTarget = target;
                    g_HasGoogleTarget = hasTarget;
                }

                g_BrowserConnecting = false;
            });
        }
    }
	ImGui::SetWindowFontScale(1.0f);

    if(g_Sending && ImGui::Button("Стоп агента (F12)", ImVec2(-1, 32)))
        g_AgentStop = true;

    std::string browserStatus;
    int browserTabsCount;

    {
        std::lock_guard<std::mutex> lock(g_BrowserMutex);

        // Проверяем, не закрыл ли пользователь браузер
        if(g_HasGoogleTarget && !g_GoogleAI.IsBrowserAlive())
        {
            g_HasGoogleTarget = false;
            g_BrowserStatus = "Браузер был закрыт. Нажмите «Подключить Google AI»";
            g_BrowserTabsCount = 0;
        }

        browserStatus = g_BrowserStatus;
        browserTabsCount = g_BrowserTabsCount;
    }

    // Цвет статуса
    bool isReady = false;
    {
        std::lock_guard<std::mutex> lock(g_BrowserMutex);
        isReady = g_HasGoogleTarget && g_GoogleAI.IsBrowserAlive() && !g_BrowserConnecting && !g_Sending;
    }

    if(isReady)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.30f, 0.85f, 0.40f, 1.0f)); // зелёный
    else
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.35f, 0.35f, 1.0f)); // красный

    ImGui::TextWrapped("%s", browserStatus.c_str());
    ImGui::PopStyleColor();

    ImGui::Text("Вкладок: %d", browserTabsCount);

    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("Main", ImVec2(0, 0), true);

    ImGui::Text("AI Agent");
    ImGui::SameLine();
    ImGui::TextDisabled("Локальный интерфейс");
    ImGui::Separator();

    ImGui::BeginChild("Messages", ImVec2(0, -75), false);

    // Запоминаем, был ли пользователь в самом низу
    static bool stickToBottom = true;
    static int settleFrames = 0;

    if(IsIconic(g_Hwnd) || ImGui::GetIO().DisplaySize.x < 50.0f)
        settleFrames = 10;            // окно свёрнуто, не трогаем состояние
    else if(settleFrames > 0)
        --settleFrames;               // несколько кадров после разворота тоже игнорируем

    if(settleFrames == 0)
    {
        float scrollY = ImGui::GetScrollY();
        float scrollMaxY = ImGui::GetScrollMaxY();

        // "в самом низу", если разница меньше 40 пикселей
        stickToBottom = (scrollMaxY <= 0.0f) || (scrollY >= scrollMaxY - 40.0f);
    }

    bool wasAtBottom = stickToBottom;

	{
		std::lock_guard<std::mutex> lock(g_BrowserMutex);
		UpdateStreamAnimation();
		messages = g_Messages;
	}

    for(const std::string &message : messages)
    {
        if(message.rfind("[[IMG:", 0) == 0 && message.size() > 8 &&
           message.compare(message.size() - 2, 2, "]]") == 0)
        {
            std::string path = message.substr(6, message.size() - 8);
            ImageTex &tex = GetImage(path);

            ImGui::Spacing();
            if(tex.srv)
            {
                float avail = ImGui::GetContentRegionAvail().x;
                float scale = std::min(1.0f, avail / (float)tex.w);
                ImGui::Image((ImTextureID)(intptr_t)tex.srv,
                             ImVec2(tex.w * scale, tex.h * scale));
            }
            else
            {
                ImGui::TextDisabled("(изображение недоступно: %s)", path.c_str());
            }
            ImGui::Spacing();
            continue;
        }

        ImGui::Spacing();
        ImGui::PushTextWrapPos(0.0f);

        if(message.rfind("Вы: ", 0) == 0)
        {
            // Сообщение пользователя — синий цвет
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.70f, 1.0f, 1.0f));
            ImGui::SetWindowFontScale(1.25f);
            ImGui::TextWrapped("%s", message.c_str());
            ImGui::SetWindowFontScale(1.0f);
            ImGui::PopStyleColor();
        }
        else if(message.rfind("AI: ", 0) == 0)
        {
            // Ответ ИИ — крупный, с жирным/курсивом
            ImGui::SetWindowFontScale(1.3f);
            RenderRichText(message);
            ImGui::SetWindowFontScale(1.0f);
        }
        else
        {
            // Системный лог — серый и меньше
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.58f, 0.65f, 1.0f));
            ImGui::SetWindowFontScale(1.05f);
            ImGui::TextWrapped("%s", message.c_str());
            ImGui::SetWindowFontScale(1.0f);
            ImGui::PopStyleColor();
        }

        ImGui::PopTextWrapPos();
        ImGui::Spacing();
    }

    // Автопрокрутка вниз, только если пользователь был внизу
    if(wasAtBottom)
    {
        ImGui::SetScrollHereY(1.0f);
    }

    DrawScrollArrows();
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::Checkbox("Прикреплять историю переписки", &g_AttachHistory);
    ImGui::SetNextItemWidth(-265);

    // Блокируем ввод, пока идёт генерация ответа
    if(g_Sending)
        ImGui::BeginDisabled();

    bool send = ImGui::InputText(
        "##MessageInput",
        g_Input,
        sizeof(g_Input),
        ImGuiInputTextFlags_EnterReturnsTrue
    );

    ImGui::SameLine();

    bool resendRules = false;

    if(!g_AgentMode)
        ImGui::BeginDisabled();

    resendRules = ImGui::Button("↻ Напомнить правила", ImVec2(165, 0));

    if(!g_AgentMode)
        ImGui::EndDisabled();

    ImGui::SameLine();

    send |= ImGui::Button(" ➤ ", ImVec2(90, 0));

    if(g_Sending)
        ImGui::EndDisabled();

    if((send && g_Input[0] != '\0') || resendRules)
    {
        std::string prompt;

        if(resendRules)
        {
            prompt =
                "Повторно ознакомься со всеми переданными возможностями "
                "и правилами. Запомни доступные инструменты и используй их "
                "при необходимости. Сейчас ничего не выполняй, просто "
                "подтверди, что инструкции обновлены.";
        }
        else
        {
            prompt = g_Input;
            g_Input[0] = '\0';
        }

        bool canSend = false;

        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);

            if(g_BrowserConnecting)
            {
                g_Messages.push_back("Лог: Дождитесь завершения подключения браузера.");
            }
            else if(g_Sending)
            {
                g_Messages.push_back("Лог: Дождитесь завершения предыдущего запроса.");
            }
            else if(!g_HasGoogleTarget || !g_GoogleAI.IsBrowserAlive())
            {
                g_HasGoogleTarget = false;
                g_BrowserStatus = "Браузер не подключён";
                g_Messages.push_back("Лог: Подключите Google AI.");
            }
            else
            {
                canSend = true;
            }
        }

        if(canSend)
        {
            std::string promptWithHistory;
            std::string historyForFile;
            bool rulesIncluded = false;
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            // всё, что было до этого запроса, считается предыдущей перепиской
            g_HistoryCutoff = g_Messages.size();
            const std::string history = CollectHistory(g_HistoryCutoff);
            const bool attachHistoryForThisMessage = g_AttachHistory;
            g_AttachHistory = false;
            if(attachHistoryForThisMessage)
                historyForFile = history;

            rulesIncluded = g_AgentMode && (!g_RulesSent || resendRules);

            std::string intro;

            if(rulesIncluded)
                intro = AgentRules();

            if(!resendRules && !history.empty())
            {
                if(g_AgentMode)
                    intro += "К сообщению прикреплён TXT-файл с полной предыдущей историей чата. "
                        "Прочитай его полностью. Не запрашивай историю через инструмент history. "
                        "Текущий запрос пользователя имеет приоритет.\n\n";
                else
                    intro += "Контекст предыдущей переписки (последние 500 символов):\n" +
                        Utf8Last(history, 500) + "\n\n";
            }

            promptWithHistory = intro + "Текущий запрос пользователя:\n" + prompt;

            g_Messages.push_back("Вы: " + prompt);
            UpdateChatTitle(prompt);
            SaveChats();
        }

        bool hasGoogleTarget;
        BrowserTarget target;

        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            hasGoogleTarget = g_HasGoogleTarget;
            target = g_GoogleTarget;
        }

        if(g_SendThread.joinable())
            g_SendThread.join();

        size_t responseIndex = 0;

        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_Messages.push_back("AI: ");
            responseIndex = g_Messages.size() - 1;
            g_StreamTarget.clear();
            g_StreamDisplayedBytes = 0;
            g_StreamResponseIndex = responseIndex;
            g_StreamAccumulator = 0.0f;
            g_StreamTyping = true;
            g_StreamFinished = false;
        }
            g_Sending = true;
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            g_BrowserStatus = "Отправляю сообщение в Google AI...";
        }
            g_AgentStop = false;

            g_SendThread = std::thread([promptWithHistory, historyForFile, target, responseIndex, rulesIncluded]()
            {
                std::string answer;
                std::string historyFilePath;
                bool sendSuccess = false;

                try
                {
                    if(!historyForFile.empty() &&
                        !WriteHistoryFile(historyForFile, historyFilePath))
                    {
                        PostLog("Ошибка: не удалось создать файл истории чата.");
                    }
                    else
                    {
                        sendSuccess = RunAgent(
                            target,
                            promptWithHistory,
                            historyFilePath,
                            responseIndex,
                            answer
                        );
                    }
                }
                catch(const std::exception &e)
                {
                    PostLog(std::string("Ошибка: ") + e.what());
                }
                catch(...)
                {
                    PostLog("Неизвестная ошибка агента");
                }

                {
                    std::lock_guard<std::mutex> lock(g_BrowserMutex);
                    g_BrowserStatus = sendSuccess ? "" : g_GoogleAI.GetLastError();
                    if(sendSuccess && rulesIncluded)
                        g_RulesSent = true;
                }

                // Автопоиск карты на странице (как раньше)
                if(sendSuccess &&
                    answer.find("[[TOOL:map]]") == std::string::npos &&
                    answer.find("google.com/maps") == std::string::npos &&
                    answer.find("maps.google.com") == std::string::npos)
                {
                    std::string mapFound;

                    const char *mapCheckScript = R"JS(
                        (() => {
                            const imgs = [...document.querySelectorAll('[data-test-id="mtc"] img')];
                            return imgs.some(img => img.complete && img.naturalWidth > 0) ? "1" : "0";
                        })()
                    )JS";

                    if(g_GoogleAI.EvaluateJs(target, mapCheckScript, mapFound) &&
                        mapFound == "1" &&
                        !g_MapBusy.exchange(true))
                    {
                        FetchMapAndPost();
                        g_MapBusy = false;
                    }
                }

                SaveChats();
                g_Sending = false;
            });
        }
    }

    ImGui::EndChild();

    if(g_ConfirmState == 1)
        ImGui::OpenPopup("Подтверждение");

    if(ImGui::BeginPopupModal("Подтверждение", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        std::string t;
        {
            std::lock_guard<std::mutex> lock(g_BrowserMutex);
            t = g_ConfirmText;
        }

        ImGui::TextWrapped("%s", t.c_str());
        ImGui::Spacing();

        if(ImGui::Button("Разрешить", ImVec2(140, 0)))
        {
            g_ConfirmState = 2;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if(ImGui::Button("Отклонить", ImVec2(140, 0)))
        {
            g_ConfirmState = 3;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if(g_ShowSettings)
    {
        ImGui::OpenPopup("Настройки##settings");
        g_ShowSettings = false;
    }

    if(ImGui::BeginPopupModal("Настройки##settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextDisabled("АГЕНТ");
        ImGui::Checkbox("Управление ПК", &g_AgentMode);
        ImGui::Checkbox("Без подтверждений", &g_AutoApprove);

        ImGui::Spacing();
        ImGui::TextDisabled("БРАУЗЕР");
        ImGui::Checkbox("Разворачивать браузер", &g_RestoreBrowser);
        ImGui::Checkbox("Прятать браузер за экран", &g_HideBrowser);

        ImGui::Spacing();
        ImGui::TextDisabled("ОКНА И СНИМКИ");
        ImGui::Checkbox("Разворачивать новые окна на весь экран", &g_AutoMaximize);
        ImGui::Checkbox("Координатная сетка на снимках", &g_ShotGrid);

        ImGui::Spacing();
        ImGui::TextDisabled("ТЕКСТ");
        ImGui::Checkbox("Показывать ответ сразу, без анимации печати", &g_InstantText);

        ImGui::Spacing();
        if(ImGui::Button("Закрыть", ImVec2(180, 0)))
            ImGui::CloseCurrentPopup();

        ImGui::EndPopup();
    }

    ImGui::End();
}

int WINAPI WinMain(
    HINSTANCE hInstance,
    HINSTANCE,
    LPSTR,
    int
)
{
    WNDCLASSEX wc = {
        sizeof(WNDCLASSEX),
        CS_CLASSDC,
        WndProc,
        0L,
        0L,
        hInstance,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        _T("AIAgentWindow"),
        nullptr
    };

    RegisterClassEx(&wc);

    HWND hwnd = CreateWindow(
        wc.lpszClassName,
        _T("AI Agent"),
        WS_OVERLAPPEDWINDOW,
        100,
        100,
        1100,
        720,
        nullptr,
        nullptr,
        wc.hInstance,
        nullptr
    );

    g_Hwnd = hwnd;
    SetProcessDPIAware(); // иначе координаты кликов смещены на масштабе Windows выше 100%

    if(!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        UnregisterClass(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ApplyStyle();
    LoadChats();
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    bool done = false;

    while(!done)
    {
        MSG msg;

        while(PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);

            if(msg.message == WM_QUIT)
                done = true;
        }

        if(done)
            break;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        RenderInterface();

        ImGui::Render();

        const float clearColor[4] = {
            0.055f,
            0.06f,
            0.075f,
            1.0f
        };

        g_pd3dDeviceContext->OMSetRenderTargets(
            1,
            &g_mainRenderTargetView,
            nullptr
        );

        g_pd3dDeviceContext->ClearRenderTargetView(
            g_mainRenderTargetView,
            clearColor
        );

        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(1, 0);
    }
    g_AgentStop = true; // разбудить цикл агента и ожидание подтверждения

    if(g_BrowserThread.joinable())
        g_BrowserThread.join();

    if(g_SendThread.joinable())
        g_SendThread.join();

    if(g_MapThread.joinable())
        g_MapThread.join();
    ReleaseImages();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();

    DestroyWindow(hwnd);
    UnregisterClass(wc.lpszClassName, wc.hInstance);

    return 0;
}
