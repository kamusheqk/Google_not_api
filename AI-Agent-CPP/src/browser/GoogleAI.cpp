
#include "GoogleAI.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>
#include <cstdlib>

namespace
{
    constexpr INTERNET_PORT BROWSER_PORT = 9222;

    std::wstring GetBrowserProfilePath()
    {
        wchar_t localAppData[MAX_PATH] = {};

        DWORD length = GetEnvironmentVariableW(
            L"LOCALAPPDATA",
            localAppData,
            MAX_PATH
        );

        std::wstring basePath;

        if(length > 0 && length < MAX_PATH)
            basePath = localAppData;
        else
            basePath = L".";

        return basePath + L"\\AIAgentBrowserProfile";
    }

    bool FileExists(const std::wstring &path)
    {
        DWORD attributes = GetFileAttributesW(path.c_str());

        return attributes != INVALID_FILE_ATTRIBUTES &&
            !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    }


    std::string JsonString(const std::string &json, const std::string &key)
    {
        std::string search = "\"" + key + "\"";
        size_t position = json.find(search);

        if(position == std::string::npos)
            return "";

        position = json.find(':', position + search.size());

        if(position == std::string::npos)
            return "";

        position = json.find('"', position + 1);

        if(position == std::string::npos)
            return "";

        ++position;

        std::string result;

        auto AppendUtf8 = [&](unsigned int code)
        {
            if(code <= 0x7F)
                result += static_cast<char>(code);
            else if(code <= 0x7FF)
            {
                result += static_cast<char>(0xC0 | (code >> 6));
                result += static_cast<char>(0x80 | (code & 0x3F));
            }
            else if(code <= 0xFFFF)
            {
                result += static_cast<char>(0xE0 | (code >> 12));
                result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                result += static_cast<char>(0x80 | (code & 0x3F));
            }
            else
            {
                result += static_cast<char>(0xF0 | (code >> 18));
                result += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                result += static_cast<char>(0x80 | (code & 0x3F));
            }
        };

        auto ReadHex = [&](size_t offset, unsigned int &value)
        {
            if(offset + 4 > json.size())
                return false;

            value = 0;

            for(int i = 0; i < 4; ++i)
            {
                char c = json[offset + i];
                value <<= 4;

                if(c >= '0' && c <= '9')
                    value |= c - '0';
                else if(c >= 'a' && c <= 'f')
                    value |= c - 'a' + 10;
                else if(c >= 'A' && c <= 'F')
                    value |= c - 'A' + 10;
                else
                    return false;
            }

            return true;
        };

        while(position < json.size())
        {
            char c = json[position++];

            if(c == '"')
                return result;

            if(c != '\\')
            {
                result += c;
                continue;
            }

            if(position >= json.size())
                break;

            char escaped = json[position++];

            switch(escaped)
            {
            case '"': result += '"'; break;
            case '\\': result += '\\'; break;
            case '/': result += '/'; break;
            case 'n': result += '\n'; break;
            case 'r': result += '\r'; break;
            case 't': result += '\t'; break;
            case 'b': result += '\b'; break;
            case 'f': result += '\f'; break;

            case 'u':
            {
                unsigned int code = 0;

                if(!ReadHex(position, code))
                    return result;

                position += 4;

                if(code >= 0xD800 && code <= 0xDBFF)
                {
                    unsigned int low = 0;

                    if(position + 6 <= json.size() &&
                        json[position] == '\\' &&
                        json[position + 1] == 'u' &&
                        ReadHex(position + 2, low) &&
                        low >= 0xDC00 && low <= 0xDFFF)
                    {
                        code = 0x10000 +
                            ((code - 0xD800) << 10) +
                            (low - 0xDC00);

                        position += 6;
                    }
                    else
                    {
                        code = 0xFFFD;
                    }
                }
                else if(code >= 0xDC00 && code <= 0xDFFF)
                {
                    code = 0xFFFD;
                }

                AppendUtf8(code);
                break;
            }

            default:
                result += escaped;
                break;
            }
        }

        return result;
    }

    std::string JsonEscape(const std::string &value)
    {
        std::string result;

        for(unsigned char c : value)
        {
            if(c == '"' || c == '\\')
            {
                result += '\\';
                result += static_cast<char>(c);
            }
            else if(c == '\n')
                result += "\\n";
            else if(c == '\r')
                result += "\\r";
            else if(c == '\t')
                result += "\\t";
            else if(c < 0x20)
                result += ' ';
            else
                result += static_cast<char>(c);
        }

        return result;
    }
    std::wstring Utf8ToWide(const std::string &value)
    {
        if(value.empty())
            return L"";

        int size = MultiByteToWideChar(
            CP_UTF8, 0, value.c_str(), -1, nullptr, 0
        );

        if(size <= 0)
            return L"";

        std::wstring result(size, L'\0');

        MultiByteToWideChar(
            CP_UTF8, 0, value.c_str(), -1, result.data(), size
        );

        result.resize(size - 1);
        return result;
    }
    // убивает оставшиеся процессы браузера именно нашего профиля
    void KillLeftoverBrowser()
    {
        std::wstring cmd =
            L"powershell -NoProfile -WindowStyle Hidden -Command \""
            L"Get-CimInstance Win32_Process | Where-Object { "
            L"($_.Name -eq 'chrome.exe' -or $_.Name -eq 'msedge.exe') -and "
            L"$_.CommandLine -like '*AIAgentBrowserProfile*' } | "
            L"ForEach-Object { Stop-Process -Id $_.ProcessId -Force }\"";

        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');

        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;

        PROCESS_INFORMATION pi = {};

        if(CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            WaitForSingleObject(pi.hProcess, 8000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            Sleep(500);
        }
    }
}

bool GoogleAI::IsPortOpen() const
{
    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
        return false;

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        L"/json/version",
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    bool connected = false;

    if(request)
    {
        if(WinHttpSendRequest(
            request,
            WINHTTP_NO_ADDITIONAL_HEADERS,
            0,
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0
        ))
        {
            connected = WinHttpReceiveResponse(
                request,
                nullptr
            ) != FALSE;
        }

        WinHttpCloseHandle(request);
    }

    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    return connected;
}

bool GoogleAI::HttpGet(
    const std::wstring &path,
    std::string &response
)
{
    response.clear();

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать HTTP-сессию WinHTTP";
        return false;
    }

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к Chrome/Edge";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать HTTP-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    bool success = false;

    if(WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) && WinHttpReceiveResponse(request, nullptr))
    {
        DWORD available = 0;

        while(WinHttpQueryDataAvailable(request, &available) && available > 0)
        {
            std::vector<char> buffer(available);

            DWORD downloaded = 0;

            if(!WinHttpReadData(
                request,
                buffer.data(),
                available,
                &downloaded
            ))
            {
                m_LastError = "Ошибка чтения ответа браузера";
                break;
            }

            response.append(buffer.data(), downloaded);
        }

        success = true;
    }
    else
    {
        m_LastError = "Не удалось получить ответ от браузера";
    }

    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    return success;
}

bool GoogleAI::StartBrowser()
{
    std::vector<std::wstring> candidates;

    wchar_t programFiles[MAX_PATH] = {};
    wchar_t programFilesX86[MAX_PATH] = {};
    wchar_t localAppData[MAX_PATH] = {};

    GetEnvironmentVariableW(
        L"ProgramFiles",
        programFiles,
        MAX_PATH
    );

    GetEnvironmentVariableW(
        L"ProgramFiles(x86)",
        programFilesX86,
        MAX_PATH
    );

    GetEnvironmentVariableW(
        L"LOCALAPPDATA",
        localAppData,
        MAX_PATH
    );

    if(wcslen(programFiles) > 0)
    {
        candidates.push_back(
            std::wstring(programFiles) +
            L"\\Google\\Chrome\\Application\\chrome.exe"
        );

        candidates.push_back(
            std::wstring(programFiles) +
            L"\\Microsoft\\Edge\\Application\\msedge.exe"
        );
    }

    if(wcslen(programFilesX86) > 0)
    {
        candidates.push_back(
            std::wstring(programFilesX86) +
            L"\\Google\\Chrome\\Application\\chrome.exe"
        );

        candidates.push_back(
            std::wstring(programFilesX86) +
            L"\\Microsoft\\Edge\\Application\\msedge.exe"
        );
    }

    if(wcslen(localAppData) > 0)
    {
        candidates.push_back(
            std::wstring(localAppData) +
            L"\\Google\\Chrome\\Application\\chrome.exe"
        );

        candidates.push_back(
            std::wstring(localAppData) +
            L"\\Microsoft\\Edge\\Application\\msedge.exe"
        );
    }

    auto browser = std::find_if(
        candidates.begin(),
        candidates.end(),
        FileExists
    );

    if(browser == candidates.end())
    {
        m_LastError = "Chrome или Edge не найден";
        return false;
    }

    std::wstring profilePath = GetBrowserProfilePath();

    CreateDirectoryW(profilePath.c_str(), nullptr);

    std::wstring command =
        L"\"" + *browser +
        L"\" --remote-debugging-port=9222"
        L" --window-position=-32000,-32000"
        L" --window-size=600,500"
        L" --force-renderer-accessibility"
        L" --disable-background-timer-throttling"
        L" --disable-renderer-backgrounding"
        L" --disable-backgrounding-occluded-windows"
        L" --disable-features=CalculateNativeWinOcclusion"
        L" --user-data-dir=\"" + profilePath + L"\""
        L" https://www.google.com/";

    // порт закрыт (иначе мы бы сюда не попали), значит возможный старый процесс мёртвый
    KillLeftoverBrowser();

    std::vector<wchar_t> commandLine(
        command.begin(),
        command.end()
    );

    commandLine.push_back(L'\0');

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = SW_SHOWNOACTIVATE;

    PROCESS_INFORMATION processInfo = {};

    BOOL started = CreateProcessW(
        browser->c_str(),
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        nullptr,
        &startupInfo,
        &processInfo
    );

    if(!started)
    {
        m_LastError = "Не удалось запустить браузер";
        return false;
    }

    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);

    for(int i = 0; i < 40; ++i)
    {
        if(IsPortOpen())
            return true;

        std::this_thread::sleep_for(
            std::chrono::milliseconds(500)
        );
    }

    m_LastError = "Браузер запущен, но порт 9222 не открылся";
    return false;
}

bool GoogleAI::EnsureBrowserDebug()
{
    if(IsPortOpen())
        return true;

    return StartBrowser();
}

bool GoogleAI::Connect()
{
    m_Connected = false;

    if(!EnsureBrowserDebug())
        return false;

    std::string response;

    if(!HttpGet(L"/json/version", response))
        return false;

    if(JsonString(response, "Browser").empty())
    {
        m_LastError = "Браузер не вернул информацию CDP";
        return false;
    }

    m_Connected = true;
    m_LastError.clear();

    return true;
}

bool GoogleAI::IsConnected() const
{
    return m_Connected;
}

bool GoogleAI::IsBrowserAlive() const
{
    return IsPortOpen();
}

std::vector<BrowserTarget> GoogleAI::GetTabs()
{
    std::vector<BrowserTarget> tabs;

    if(!m_Connected)
    {
        m_LastError = "Сначала подключитесь к браузеру";
        return tabs;
    }

    std::string response;

    if(!HttpGet(L"/json/list", response))
        return tabs;

    size_t position = 0;

    while((position = response.find("\"type\"", position)) != std::string::npos)
    {
        size_t start = response.rfind('{', position);

        if(start == std::string::npos)
            break;

        size_t end = response.find('}', position);

        if(end == std::string::npos)
            break;

        std::string object = response.substr(start, end - start + 1);

        BrowserTarget target;

        target.id = JsonString(object, "id");
        target.type = JsonString(object, "type");
        target.title = JsonString(object, "title");
        target.url = JsonString(object, "url");
        target.webSocketDebuggerUrl = JsonString(object, "webSocketDebuggerUrl");

        if(!target.id.empty() && target.type == "page")
            tabs.push_back(std::move(target));

        position = end + 1;
    }

    m_LastError.clear();
    return tabs;
}

bool GoogleAI::OpenAiMode(const BrowserTarget &target, std::string &result)
{
    result.clear();

    if(target.webSocketDebuggerUrl.empty())
    {
        m_LastError = "У вкладки отсутствует WebSocket URL";
        return false;
    }

    size_t pathPosition = target.webSocketDebuggerUrl.find("/devtools/");

    if(pathPosition == std::string::npos)
    {
        m_LastError = "Некорректный WebSocket URL";
        return false;
    }

    std::wstring path = Utf8ToWide(
        target.webSocketDebuggerUrl.substr(pathPosition)
    );

    if(path.empty())
    {
        m_LastError = "Не удалось преобразовать WebSocket URL";
        return false;
    }

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать WebSocket-сессию";
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 40000);

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к WebSocket";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать WebSocket-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSetOption(
        request,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
        nullptr,
        0
    ))
    {
        m_LastError = "Не удалось включить WebSocket";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) || !WinHttpReceiveResponse(request, nullptr))
    {
        m_LastError = "Не удалось выполнить WebSocket handshake";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(
        request,
        0
    );

    WinHttpCloseHandle(request);

    if(!websocket)
    {
        m_LastError = "Браузер отклонил WebSocket-подключение";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    auto SendCDP = [&](const std::string &message)
    {
        return WinHttpWebSocketSend(
            websocket,
            WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char *>(message.data()),
            static_cast<DWORD>(message.size())
        ) == NO_ERROR;
    };

    auto ReceiveCDP = [&](std::string &message, int timeout)
    {
        message.clear();

        for(int i = 0; i < timeout; ++i)
        {
            char buffer[8192];
            DWORD bytesRead = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

            DWORD error = WinHttpWebSocketReceive(
                websocket,
                buffer,
                sizeof(buffer),
                &bytesRead,
                &bufferType
            );

            if(error != NO_ERROR)
                return false;

            message.append(buffer, bytesRead);

            while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
            {
                error = WinHttpWebSocketReceive(
                    websocket,
                    buffer,
                    sizeof(buffer),
                    &bytesRead,
                    &bufferType
                );

                if(error != NO_ERROR)
                    return false;

                message.append(buffer, bytesRead);
            }

            return true;
        }

        return false;
    };

    if(!SendCDP("{\"id\":10,\"method\":\"Runtime.enable\"}"))
    {
        m_LastError = "Не удалось включить Runtime";
        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    bool runtimeEnabled = false;
    bool contextReady = false;

    for(int i = 0; i < 30 && !contextReady; ++i)
    {
        std::string event;

        if(!ReceiveCDP(event, 1))
            break;

        if(event.find("\"id\":10") != std::string::npos)
            runtimeEnabled = true;

        if(event.find("\"method\":\"Runtime.executionContextCreated\"") != std::string::npos ||
            event.find("\"method\": \"Runtime.executionContextCreated\"") != std::string::npos)
            contextReady = true;

        if(runtimeEnabled && contextReady)
            break;
    }

    if(!contextReady)
    {
        m_LastError = "JavaScript-контекст страницы не появился";
        WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }


const std::string expression = R"JS(
(async () => {
	const wait = ms => new Promise(r => setTimeout(r, ms));
	const visible = el => {
		if(!el) return false;
		const rect = el.getBoundingClientRect();
		const style = getComputedStyle(el);
		return rect.width > 0 && rect.height > 0 &&
			style.display !== 'none' &&
			style.visibility !== 'hidden';
	};

	const findAiEditor = () => document.querySelector(
		'rich-textarea [contenteditable="true"], ' +
		'textarea.ITIRGe'
	);

	const findSearch = () => document.querySelector('textarea[name="q"]');

	const findButton = () => Array.from(
		document.querySelectorAll('button, [role="button"], a')
	).find(el => {
		const text = (
			(el.innerText || '') + ' ' +
			(el.getAttribute('aria-label') || '') + ' ' +
			(el.getAttribute('title') || '')
		).toLowerCase();

		return visible(el) &&
			(text.includes('режим ии') || text.includes('ai mode'));
	});

	// ждём загрузку страницы: либо уже AI Mode, либо обычное поле поиска
	const readyDeadline = Date.now() + 20000;

	while(Date.now() < readyDeadline)
	{
		if(visible(findAiEditor()))
			return 'AI_MODE_OPEN';

		if(visible(findSearch()))
			break;

		await wait(300);
	}

	const editor = findSearch();

	if(!visible(editor))
		return 'GOOGLE_SEARCH_FIELD_NOT_FOUND';

	editor.focus();

	const setter = Object.getOwnPropertyDescriptor(
		HTMLTextAreaElement.prototype, 'value'
	).set;

	setter.call(editor, '.');
	editor.dispatchEvent(new Event('input', { bubbles: true }));
	editor.dispatchEvent(new Event('change', { bubbles: true }));

	// кнопка "Режим ИИ" может появиться чуть позже поля
	let button = null;
	const buttonDeadline = Date.now() + 10000;

	while(Date.now() < buttonDeadline)
	{
		button = findButton();

		if(button)
			break;

		await wait(300);
	}

	if(!button)
		return 'AI_BUTTON_NOT_FOUND';

	button.click();

	return 'AI_NAVIGATION_STARTED';
})()
)JS";
    const std::string bindingCommand =
        "{\"id\":11,\"method\":\"Runtime.addBinding\","
        "\"params\":{\"name\":\"__agentStream\"}}";

	DWORD bindingResult = WinHttpWebSocketSend(
		websocket,
		WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
		const_cast<char *>(bindingCommand.data()),
		static_cast<DWORD>(bindingCommand.size())
	);

	if(bindingResult != NO_ERROR)
	{
		m_LastError = "Не удалось создать потоковый канал";
		WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
		WinHttpCloseHandle(websocket);
		WinHttpCloseHandle(connection);
		WinHttpCloseHandle(session);
		return false;
	}
    const std::string command =
        "{\"id\":1,\"method\":\"Runtime.evaluate\","
        "\"params\":{\"expression\":\"" + JsonEscape(expression) +
        "\",\"awaitPromise\":true,\"userGesture\":true,"
        "\"returnByValue\":true}}";

    DWORD sendResult = WinHttpWebSocketSend(
        websocket,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char *>(command.data()),
        static_cast<DWORD>(command.size())
    );

    if(sendResult != NO_ERROR)
    {
        m_LastError = "Не удалось отправить CDP-команду";
        WinHttpWebSocketClose(
            websocket,
            WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
            nullptr,
            0
        );
        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    bool received = false;
    std::string response;

    for(int attempt = 0; attempt < 30; ++attempt)
    {
        char buffer[8192];
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

        DWORD receiveResult = WinHttpWebSocketReceive(
            websocket,
            buffer,
            sizeof(buffer),
            &bytesRead,
            &bufferType
        );

        if(receiveResult != NO_ERROR)
            break;

        response.append(buffer, bytesRead);

        while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
        {
            receiveResult = WinHttpWebSocketReceive(
                websocket,
                buffer,
                sizeof(buffer),
                &bytesRead,
                &bufferType
            );

            if(receiveResult != NO_ERROR)
                break;

            response.append(buffer, bytesRead);
        }

        if(receiveResult != NO_ERROR)
            break;

        size_t idPosition = response.find("\"id\"");
        if(idPosition != std::string::npos)
        {
            idPosition = response.find(':', idPosition + 4);

            if(idPosition != std::string::npos)
            {
                ++idPosition;

                while(idPosition < response.size() &&
                    (response[idPosition] == ' ' || response[idPosition] == '\t'))
                    ++idPosition;

                if(idPosition < response.size() &&
                    response[idPosition] == '1' &&
                    (idPosition + 1 == response.size() ||
                    response[idPosition + 1] == ',' ||
                    response[idPosition + 1] == '}'))
                {
                    received = true;
                    break;
                }
            }
        }

        response.clear();
    }

    if(received)
    {
        result = JsonString(response, "value");

        if(result == "AI_NAVIGATION_STARTED")
        {
            m_LastError.clear();
        }
        else if(result == "AI_MODE_OPEN")
        {
            m_LastError.clear();
        }
        else if(result == "AI_TAB_NOT_FOUND")
        {
            m_LastError.clear();
        }
        else if(result == "AI_TAB_NOT_FOUND")
        {
            m_LastError = "Не найдена вкладка Режим ИИ";
        }
        else if(result == "AI_BUTTON_NOT_FOUND")
        {
            m_LastError = "Не найдена кнопка Режима ИИ";
        }
        else if(result == "GOOGLE_SEARCH_FIELD_NOT_FOUND")
        {
            m_LastError = "Не найдено обычное поле поиска Google";
        }
        else if(result == "AI_NAVIGATION_WITHOUT_EDITOR")
        {
            m_LastError = "Google перешёл на другую страницу, но поле AI Mode не появилось";
        }
        else if(result == "AI_EDITOR_NOT_FOUND")
        {
            m_LastError = "Google не открыл поле ввода AI Mode за 60 секунд";
        }
        else if(result == "EDITOR_NOT_FOUND")
        {
            m_LastError = "Кнопка нажата, но поле ввода не появилось";
        }
        else if(result == "INITIAL_SEND_BUTTON_NOT_FOUND")
        {
            m_LastError = "Не найдена кнопка отправки первого сообщения";
        }
        else if(result == "AI_NAVIGATION_TIMEOUT")
        {
            m_LastError = "Google не завершил переход в AI Mode";
        }
        else
        {
            m_LastError = "Неизвестный ответ Google AI. Значение: [" + result +
                "]. Ответ CDP: " + response.substr(0, 1500);
        }
    }
    else
    {
        m_LastError = "Не получен ответ от страницы через WebSocket";
    }
    WinHttpWebSocketClose(
        websocket,
        WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
        nullptr,
        0
    );

    WinHttpCloseHandle(websocket);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    return received &&
	(result == "AI_NAVIGATION_STARTED" || result == "AI_MODE_OPEN");
}
bool GoogleAI::SendPrompt(
	const BrowserTarget &target,
	const std::string &prompt,
	std::string &responseText,
	const std::function<void(const std::string &)> &onUpdate
)
{
    responseText.clear();

    if(!m_Connected)
    {
        m_LastError = "Сначала подключитесь к браузеру";
        return false;
    }

    if(prompt.empty())
    {
        m_LastError = "Сообщение пустое";
        return false;
    }

    size_t pathPosition = target.webSocketDebuggerUrl.find("/devtools/");

    if(pathPosition == std::string::npos)
    {
        m_LastError = "Некорректный WebSocket URL";
        return false;
    }

    std::wstring path = Utf8ToWide(
        target.webSocketDebuggerUrl.substr(pathPosition)
    );

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать WebSocket-сессию";
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 100000);

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к браузеру";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать WebSocket-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    WinHttpSetOption(
        request,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
        nullptr,
        0
    );

    if(!WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) || !WinHttpReceiveResponse(request, nullptr))
    {
        m_LastError = "Не удалось выполнить WebSocket handshake";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(request, 0);
    WinHttpCloseHandle(request);

    if(!websocket)
    {
        m_LastError = "Не удалось открыть WebSocket";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }
	auto SendCDPCommand = [&](const std::string &command)
	{
		return WinHttpWebSocketSend(
			websocket,
			WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
			const_cast<char *>(command.data()),
			static_cast<DWORD>(command.size())
		) == NO_ERROR;
	};

	auto WaitCDPResponse = [&](int id, std::string *out = nullptr)
	{
		for(int attempt = 0; attempt < 100; ++attempt)
		{
			std::string message;
			char buffer[16384];
			DWORD bytesRead = 0;
			WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

			DWORD receiveResult = WinHttpWebSocketReceive(
				websocket,
				buffer,
				sizeof(buffer),
				&bytesRead,
				&bufferType
			);

			if(receiveResult != NO_ERROR)
				return false;

			message.append(buffer, bytesRead);

			while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
			{
				receiveResult = WinHttpWebSocketReceive(
					websocket,
					buffer,
					sizeof(buffer),
					&bytesRead,
					&bufferType
				);

				if(receiveResult != NO_ERROR)
					return false;

				message.append(buffer, bytesRead);
			}

			const std::string head = "{\"id\":" + std::to_string(id);

			if(message.compare(0, head.size(), head) == 0 &&
				message.size() > head.size() &&
				(message[head.size()] == ',' || message[head.size()] == '}'))
			{
				if(out)
					*out = message;
				return true;
			}
		}

		return false;
	};

	if(!SendCDPCommand(
		"{\"id\":1,\"method\":\"Runtime.enable\"}"
	) || !WaitCDPResponse(1))
	{
		m_LastError = "Не удалось включить Runtime";
		WinHttpCloseHandle(websocket);
		WinHttpCloseHandle(connection);
		WinHttpCloseHandle(session);
		return false;
	}

	if(!SendCDPCommand(
		"{\"id\":2,\"method\":\"Runtime.addBinding\","
		"\"params\":{\"name\":\"__agentStream\"}}"
	) || !WaitCDPResponse(2))
	{
		m_LastError = "Не удалось зарегистрировать потоковый канал";
		WinHttpCloseHandle(websocket);
		WinHttpCloseHandle(connection);
		WinHttpCloseHandle(session);
		return false;
	}

	// страница считает себя сфокусированной и видимой, даже если окно свёрнуто
	SendCDPCommand(
		"{\"id\":4,\"method\":\"Emulation.setFocusEmulationEnabled\","
		"\"params\":{\"enabled\":true}}"
	);
	WaitCDPResponse(4);

	SendCDPCommand(
		"{\"id\":5,\"method\":\"Page.setWebLifecycleState\","
		"\"params\":{\"state\":\"active\"}}"
	);
	WaitCDPResponse(5);

	int browserWindowId = 0;
	bool restoredFromMinimized = false;

	if(restoreBrowser || hideBrowser)
	{
		std::string info;
		SendCDPCommand("{\"id\":7,\"method\":\"Browser.getWindowForTarget\"}");

		if(WaitCDPResponse(7, &info))
		{
			size_t p = info.find("\"windowId\"");

			if(p != std::string::npos)
			{
				p = info.find(':', p);

				if(p != std::string::npos)
					browserWindowId = atoi(info.c_str() + p + 1);
			}

			if(browserWindowId > 0 && JsonString(info, "windowState") != "normal")
			{
				SendCDPCommand(
					"{\"id\":8,\"method\":\"Browser.setWindowBounds\","
					"\"params\":{\"windowId\":" + std::to_string(browserWindowId) +
					",\"bounds\":{\"windowState\":\"normal\"}}}"
				);
				WaitCDPResponse(8);
				restoredFromMinimized = !hideBrowser;
				std::this_thread::sleep_for(std::chrono::milliseconds(300));
			}

			if(hideBrowser && browserWindowId > 0)
			{
				SendCDPCommand(
					"{\"id\":10,\"method\":\"Browser.setWindowBounds\","
					"\"params\":{\"windowId\":" + std::to_string(browserWindowId) +
					",\"bounds\":{\"left\":-32000,\"top\":-32000,"
					"\"width\":600,\"height\":500}}}"
				);
				WaitCDPResponse(10);
			}
		}
	}

	if((restoreBrowser && !hideBrowser) || bringToFront)
	{
		SendCDPCommand("{\"id\":6,\"method\":\"Page.bringToFront\"}");
		WaitCDPResponse(6);
		std::this_thread::sleep_for(std::chrono::milliseconds(400));
	}

	const std::string expression =
		std::string(R"JS((async () => {
			const prompt = )JS") + "\"" + JsonEscape(prompt) + "\"" + R"JS(;

			const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
            const getAnswerText = () => {
                const promptElement = [...document.querySelectorAll(
                    ".ilZyRc.R7mRQb"
                )]
                    .filter(el => (el.innerText || "").includes(
                        "Текущий запрос пользователя:"
                    ))
                    .at(-1);

                let answer = null;

                const container = promptElement?.parentElement?.children?.[2];

                if(container)
                    answer = container.querySelector(
                        ".CKgc1d .pWvJNd .mZJni"
                    );

                // запасной путь: последний ответ на странице,
                // но только если он появился после отправки
                if(!answer)
                {
                    const all = document.querySelectorAll(
                        ".CKgc1d .pWvJNd .mZJni"
                    );

                    if(all.length > (window.__answersBefore || 0))
                        answer = all[all.length - 1];
                }

                if(!answer)
                    return "";

                const main = answer.querySelector(".n6owBd.awi2gc");
                const ending = answer.querySelector(
                    ".AHmQrc .n6owBd.awi2gc"
                );

                const SKIP_TAGS = new Set(["SCRIPT","STYLE","BUTTON","IMG","SVG","NOSCRIPT"]);

                const toText = node => {
                    if(node.nodeType === 3)
                        return node.textContent;

                    if(node.nodeType !== 1)
                        return "";

                    const tag = node.tagName.toUpperCase();

                    if(SKIP_TAGS.has(tag))
                        return "";

                    if(node.hidden ||
                        node.getAttribute("aria-hidden") === "true" ||
                        node.matches(".WBgIic, .NMq1me, .a2TNg, .iMHp6c, .ZIumpf, .YHsVn"))
                        return "";

                    // обёртка блока кода: берём только сам код
                    if(node.matches(".aiModeUiCodeBlock__Container, .fMjZBb"))
                    {
                        const pre = node.querySelector(".PGvq2d");

                        if(!pre)
                            return "";

                        const code = (pre.innerText || pre.textContent || "")
                            .replace(/\u00a0/g, " ")
                            .replace(/\n+$/, "");

                        return "\n\uE002" + code + "\uE002\n";
                    }

                    const display = getComputedStyle(node).display;

                    if(display === "none")
                        return "";

                    if(tag === "BR")
                        return "\n";

                    if(tag === "UL" || tag === "OL")
                    {
                        const ordered = tag === "OL";
                        const start = Number(node.getAttribute("start")) || 1;
                        let index = 0;
                        let out = "\n";

                        for(const item of node.children)
                        {
                            if(item.tagName !== "LI")
                                continue;

                            const prefix = ordered ? (start + index) + ". " : "• ";
                            out += prefix + toText(item).replace(/^\s+/, "").replace(/[ \t]+$/, "") + "\n";
                            ++index;
                        }

                        return out;
                    }

                    if(tag === "PRE" || node.matches(".PGvq2d"))
                    {
                        const code = (node.innerText || node.textContent || "")
                            .replace(/\u00a0/g, " ")
                            .replace(/\n+$/, "");

                        return "\n\uE002" + code + "\uE002\n";
                    }

                    let text = "";

                    for(const child of node.childNodes)
                        text += toText(child);

                    if(tag === "STRONG" || tag === "B")
                        text = "\uE000" + text + "\uE000";
                    else if(tag === "EM" || tag === "I")
                        text = "\uE001" + text + "\uE001";

                    const isInline =
                        display.startsWith("inline") ||
                        display === "contents";

                    if(!isInline)
                        return "\n" + text.trim() + "\n";

                    return text;
                };

                const clean = el => {
                    if(!el)
                        return "";

                    // внутри кода (между \uE002) пробелы и пустые строки не трогаем
                    return toText(el)
                        .replace(/\u00a0/g, " ")
                        .split("\uE002")
                        .map((part, i) => i % 2 === 1
                            ? part
                            : part
                                .replace(/[ \t]+\n/g, "\n")
                                .replace(/\n[ \t]+/g, "\n")
                                .replace(/\n{3,}/g, "\n\n"))
                        .join("\uE002")
                        .trim();
                };

                const content = Array.from(answer.querySelectorAll(
                    ".n6owBd.awi2gc, .ZLzG0d[role='heading'], ul.XSq4R.KI3fJ, ol.T9WCjf.qkgVBf, .PGvq2d"
                )).filter((el, _, all) => !all.some(o => o !== el && o.contains(el)));
                // PGvq2d внутри списка уже учтён через toText списка

                return content
                    .map(clean)
                    .filter(Boolean)
                    .join("\n\n");
            };
			const deadline = Date.now() + 15000;
			let editor = null;

			while(Date.now() < deadline) {
				editor = document.querySelector('textarea.ITIRGe');

				if(editor && editor.getBoundingClientRect().width > 0)
					break;

				editor = null;
				await wait(300);
			}

			if(!editor)
				return 'ERROR:EDITOR_NOT_FOUND';

            // если Google ещё дописывает предыдущий ответ, ждём (до 60 с)
            {
                const busy = () => Array.from(document.querySelectorAll('button')).some(b => {
                    const l = ((b.getAttribute('aria-label') || '') + ' ' + (b.getAttribute('title') || '')).toLowerCase();
                    const r = b.getBoundingClientRect();
                    return (l.includes('остановить') || l.includes('stop')) && r.width > 0 && r.height > 0;
                });

                const busyDeadline = Date.now() + 15000;
                while(busy() && Date.now() < busyDeadline)
                    await wait(500);
            }

            const limitReachedAfterSend = (oldLimitCount) => {
                const boxes = document.querySelectorAll('.N3xW3e');

                if(boxes.length <= oldLimitCount)
                    return false;

                const box = boxes[boxes.length - 1];
                const text = (box.innerText || '').toLowerCase();

                return text.includes('достигли лимита') ||
                    text.includes('reached the limit');
            };

            const limitTime = () => {
                const r = document.querySelector('.Rzutbf');
                return r ? r.innerText.trim() : '';
            };

            const oldBody = document.body.innerText;
            const oldLimitCount = document.querySelectorAll('.N3xW3e').length;
            const oldQueryErrorCount = document.querySelectorAll('.Y3BBE').length;
            window.__answersBefore = document.querySelectorAll(
                ".CKgc1d .pWvJNd .mZJni"
            ).length;

            const norm = s => (s || '').replace(/\s+/g, ' ').trim();
            const wantedText = norm(prompt);
            const probe = wantedText.slice(-80);

            const getEditor = () => {
                const e = document.querySelector('textarea.ITIRGe');
                return (e && e.getBoundingClientRect().width > 0) ? e : null;
            };

            const isGenerating = () => Array.from(
                document.querySelectorAll('button')
            ).some(b => {
                const label = (
                    (b.getAttribute('aria-label') || '') + ' ' +
                    (b.getAttribute('title') || '')
                ).toLowerCase();
                const r = b.getBoundingClientRect();

                return (label.includes('остановить') || label.includes('stop')) &&
                    r.width > 0 && r.height > 0;
            });

            const isAccepted = () => {
                const e = getEditor();

                if(e && norm(e.value) === '')
                    return true;

                if(isGenerating())
                    return true;

                const body = norm(document.body.innerText);
                return body !== norm(oldBody) && body.includes(probe);
            };

            const setter = Object.getOwnPropertyDescriptor(
                HTMLTextAreaElement.prototype,
                'value'
            ).set;

            let accepted = false;

            for(let attempt = 0; attempt < 4 && !accepted; attempt++)
            {
                const ed = getEditor();

                if(!ed)
                {
                    await wait(500);
                    accepted = isAccepted();
                    continue;
                }

                // вставляем текст, только если он там ещё не лежит
                if(norm(ed.value) !== wantedText)
                {
                    ed.focus();
                    setter.call(ed, prompt);

                    ed.dispatchEvent(new InputEvent('input', {
                        bubbles: true,
                        inputType: 'insertText',
                        data: prompt
                    }));
                    ed.dispatchEvent(new Event('change', { bubbles: true }));

                    await wait(700);

                    // если текст не удержался (например, после вставки картинки), вводим как с клавиатуры
                    const cur = getEditor() || ed;

                    if(norm(cur.value) !== wantedText)
                    {
                        cur.focus();
                        cur.select();
                        document.execCommand('insertText', false, prompt);
                        await wait(700);
                    }
                }

                // страница могла перерисовать поле - берём его заново
                const ed2 = getEditor() || ed;

                if(norm(ed2.value) !== wantedText)
                {
                    await wait(500);
                    continue; // текст не удержался - вставим заново
                }

                // даём странице обработать ввод
                await wait(400);

                let sendButton = null;
                const sendDeadline = Date.now() + 8000;

                while(Date.now() < sendDeadline)
                {
                    sendButton = document.querySelector(
                        'button[data-xid="input-plate-send-button"][aria-label="Отправить"]'
                    );

                    if(sendButton && !sendButton.disabled)
                        break;

                    sendButton = null;
                    await wait(200);
                }

                if(sendButton)
                {
                    sendButton.click();
                }
                else
                {
                    ed2.focus();
                    ed2.dispatchEvent(new KeyboardEvent('keydown', {
                        key: 'Enter', code: 'Enter', keyCode: 13,
                        which: 13, bubbles: true
                    }));
                }

                const acceptDeadline = Date.now() + 5000;

                while(Date.now() < acceptDeadline)
                {
                    await wait(200);

                    if(isAccepted())
                    {
                        accepted = true;
                        break;
                    }
                }
            }

            const queryErrors = document.querySelectorAll('.Y3BBE');

            if(queryErrors.length > oldQueryErrorCount)
            {
                const lastError = queryErrors[queryErrors.length - 1];
                const errorText = (lastError.innerText || '').trim();

                if(errorText.includes('Не удается дать ответ на этот поисковый запрос') ||
                    errorText.includes('Unable to provide an answer'))
                    return 'ERROR:QUERY_REJECTED|' + errorText;
            }

            if(!accepted)
                return 'ERROR:SEND_NOT_ACCEPTED';

            await wait(1000);

            const limitBoxes = document.querySelectorAll('.N3xW3e');

            if(limitBoxes.length > oldLimitCount)
            {
                const lastLimit = limitBoxes[limitBoxes.length - 1];
                const limitText = (lastLimit.innerText || '').toLowerCase();
                const timeElement = lastLimit.querySelector('.Rzutbf');
                const timeText = timeElement ? timeElement.innerText.trim() : '';

                if(limitText.includes('лимит') || limitText.includes('limit'))
                    return 'ERROR:LIMIT_REACHED|' + timeText;
            }

            const start = Date.now();
            let lastStreamedResponse = '';
            let stable = 0;
            let hasResponse = false;

			while(Date.now() - start < 90000) {
				await wait(500);

                const currentResponse = getAnswerText();

                if(currentResponse) {
                    hasResponse = true;

                    if(currentResponse !== lastStreamedResponse) {
                        lastStreamedResponse = currentResponse;
                        stable = 0;

                        if(typeof window.__agentStream === 'function')
                            window.__agentStream(currentResponse);
                    }
                    else {
                        stable++;
                    }
                }

				const stopButtons = Array.from(
					document.querySelectorAll('button')
				).filter(button => {
					const label = (
						(button.getAttribute('aria-label') || '') + ' ' +
						(button.getAttribute('title') || '')
					).toLowerCase();

					const rect = button.getBoundingClientRect();
					const style = getComputedStyle(button);

					return (
						(label.includes('остановить') ||
						label.includes('stop')) &&
						rect.width > 0 &&
						rect.height > 0 &&
						style.display !== 'none' &&
						style.visibility !== 'hidden'
					);
				});

                if(hasResponse && stable >= 20)
                    return lastStreamedResponse;
            }

            return 'ERROR:RESPONSE_TIMEOUT';
		})())JS";

    const std::string command =
        "{\"id\":3,\"method\":\"Runtime.evaluate\","
        "\"params\":{\"expression\":\"" + JsonEscape(expression) +
        "\",\"awaitPromise\":true,\"userGesture\":true,"
        "\"returnByValue\":true}}";

    DWORD sendResult = WinHttpWebSocketSend(
        websocket,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char *>(command.data()),
        static_cast<DWORD>(command.size())
    );

    if(sendResult != NO_ERROR)
    {
        m_LastError = "Не удалось отправить запрос странице";
        WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    std::string result;
    bool received = false;

	for(int attempt = 0; attempt < 5000; ++attempt)
	{
		char buffer[16384];
		DWORD bytesRead = 0;
		WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

		DWORD receiveResult = WinHttpWebSocketReceive(
			websocket,
			buffer,
			sizeof(buffer),
			&bytesRead,
			&bufferType
		);

		if(receiveResult != NO_ERROR)
			break;

		result.append(buffer, bytesRead);

		while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
		{
			receiveResult = WinHttpWebSocketReceive(
				websocket,
				buffer,
				sizeof(buffer),
				&bytesRead,
				&bufferType
			);

			if(receiveResult != NO_ERROR)
				break;

			result.append(buffer, bytesRead);
		}

		if(receiveResult != NO_ERROR)
			break;

		if(result.find("\"method\":\"Runtime.bindingCalled\"") != std::string::npos ||
			result.find("\"method\": \"Runtime.bindingCalled\"") != std::string::npos)
		{
			std::string bindingName = JsonString(result, "name");

			if(bindingName == "__agentStream")
			{
				std::string partialText = JsonString(result, "payload");

				if(!partialText.empty() && onUpdate)
					onUpdate(partialText);
			}

			result.clear();
			continue;
		}

        if(result.compare(0, 7, "{\"id\":3") == 0 &&
            result.size() > 7 && (result[7] == ',' || result[7] == '}'))
		{
			received = true;
			break;
		}

		result.clear();
	}

	if(received)
	{
		if(result.find("\"exceptionDetails\"") != std::string::npos)
		{
			m_LastError = "Ошибка JavaScript Google AI: " + result.substr(0, 3000);
			responseText.clear();
		}
		else
		{
			// Сначала пробуем глубокий путь result.result.value
			std::string value = JsonString(result, "value");

			// Если не нашли — пробуем более надёжный поиск
			if(value.empty())
			{
				// Ищем "value":"...." вручную глубже
				size_t pos = result.find("\"value\"");
				if(pos != std::string::npos)
				{
					pos = result.find('"', pos + 7); // после "value"
					if(pos != std::string::npos)
					{
						++pos;
						size_t end = pos;
						while(end < result.size())
						{
							if(result[end] == '"' && result[end - 1] != '\\')
								break;
							++end;
						}
						if(end > pos)
							value = result.substr(pos, end - pos);
					}
				}
			}

			// Раскодируем простые escape-последовательности
			std::string decoded;
			for(size_t i = 0; i < value.size(); ++i)
			{
				if(value[i] == '\\' && i + 1 < value.size())
				{
					char n = value[i + 1];
					if(n == 'n') { decoded += '\n'; ++i; }
					else if(n == 'r') { decoded += '\r'; ++i; }
					else if(n == 't') { decoded += '\t'; ++i; }
					else if(n == '"') { decoded += '"'; ++i; }
					else if(n == '\\') { decoded += '\\'; ++i; }
					else decoded += value[i];
				}
				else
					decoded += value[i];
			}
			responseText = decoded;

			if(responseText.rfind("ERROR:", 0) == 0)
			{
				m_LastError = responseText;

				if(responseText == "ERROR:EDITOR_NOT_FOUND")
					m_LastError = "Не найдено поле ввода Google AI";
				else if(responseText == "ERROR:TEXT_NOT_ENTERED")
					m_LastError = "Google AI не принял введённый текст";
				else if(responseText == "ERROR:SEND_BUTTON_NOT_FOUND")
					m_LastError = "Не найдена кнопка отправки";
                else if(responseText == "ERROR:SEND_NOT_ACCEPTED")
                    m_LastError = "Google AI не подтвердил отправку сообщения";
                else if(responseText.rfind("ERROR:LIMIT_REACHED", 0) == 0)
                {
                    const std::string prefix = "ERROR:LIMIT_REACHED|";
                    std::string remainingTime;

                    if(responseText.rfind(prefix, 0) == 0)
                        remainingTime = responseText.substr(prefix.size());

                    if(!remainingTime.empty())
                        m_LastError = "Лимит достигнут 3:\nПовторное использование: " + remainingTime;
                    else
                        m_LastError = "Лимит достигнут 3:\nВремя сброса пока неизвестно.";
                }
				else if(responseText == "ERROR:RESPONSE_TIMEOUT")
					m_LastError = "Google AI не ответил за 90 секунд";

				responseText.clear();
			}
			else if(responseText.empty())
			{
				m_LastError = "Пустой ответ. CDP: " + result.substr(0, 1500);
			}
			else
			{
				m_LastError.clear();
			}
		}
	}
	else
	{
		m_LastError = "Не получен ответ от браузера";
	}

	// вернуть браузер в свёрнутое состояние, если мы его разворачивали
	if(restoredFromMinimized && browserWindowId > 0)
	{
		SendCDPCommand(
			"{\"id\":9,\"method\":\"Browser.setWindowBounds\","
			"\"params\":{\"windowId\":" + std::to_string(browserWindowId) +
			",\"bounds\":{\"windowState\":\"minimized\"}}}"
		);
		WaitCDPResponse(9);
	}

    WinHttpWebSocketClose(
        websocket,
        WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
        nullptr,
        0
    );

    WinHttpCloseHandle(websocket);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    return received && !responseText.empty() && m_LastError.empty();
}

bool GoogleAI::EvaluateJs(
    const BrowserTarget &target,
    const std::string &script,
    std::string &result
)
{
    result.clear();

    if(!m_Connected)
    {
        m_LastError = "Сначала подключитесь к браузеру";
        return false;
    }

    if(target.webSocketDebuggerUrl.empty())
    {
        m_LastError = "У вкладки отсутствует WebSocket URL";
        return false;
    }

    size_t pathPosition = target.webSocketDebuggerUrl.find("/devtools/");

    if(pathPosition == std::string::npos)
    {
        m_LastError = "Некорректный WebSocket URL";
        return false;
    }

    std::wstring path = Utf8ToWide(
        target.webSocketDebuggerUrl.substr(pathPosition)
    );

    if(path.empty())
    {
        m_LastError = "Не удалось преобразовать WebSocket URL";
        return false;
    }

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать WebSocket-сессию";
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 30000);

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к браузеру";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать WebSocket-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSetOption(
        request,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
        nullptr,
        0
    ))
    {
        m_LastError = "Не удалось включить WebSocket";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) || !WinHttpReceiveResponse(request, nullptr))
    {
        m_LastError = "Не удалось выполнить WebSocket handshake";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(
        request,
        0
    );

    WinHttpCloseHandle(request);

    if(!websocket)
    {
        m_LastError = "Не удалось открыть WebSocket";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    auto Cleanup = [&]()
    {
        WinHttpWebSocketClose(
            websocket,
            WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
            nullptr,
            0
        );

        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
    };

    const std::string command =
        "{\"id\":100,\"method\":\"Runtime.evaluate\","
        "\"params\":{\"expression\":\"" + JsonEscape(script) +
        "\",\"awaitPromise\":true,"
        "\"userGesture\":true,"
        "\"returnByValue\":true}}";

    DWORD sendResult = WinHttpWebSocketSend(
        websocket,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char *>(command.data()),
        static_cast<DWORD>(command.size())
    );

    if(sendResult != NO_ERROR)
    {
        m_LastError = "Не удалось отправить JavaScript через CDP";
        Cleanup();
        return false;
    }

    std::string response;
    bool received = false;

    for(int attempt = 0; attempt < 100; ++attempt)
    {
        char buffer[16384];
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

        DWORD receiveResult = WinHttpWebSocketReceive(
            websocket,
            buffer,
            sizeof(buffer),
            &bytesRead,
            &bufferType
        );

        if(receiveResult != NO_ERROR)
            break;

        response.append(buffer, bytesRead);

        while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
        {
            receiveResult = WinHttpWebSocketReceive(
                websocket,
                buffer,
                sizeof(buffer),
                &bytesRead,
                &bufferType
            );

            if(receiveResult != NO_ERROR)
                break;

            response.append(buffer, bytesRead);
        }

        if(receiveResult != NO_ERROR)
            break;

        size_t idPosition = response.find("\"id\"");

        if(idPosition != std::string::npos)
        {
            idPosition = response.find(':', idPosition + 4);

            if(idPosition != std::string::npos)
            {
                ++idPosition;

                while(idPosition < response.size() &&
                    (response[idPosition] == ' ' ||
                     response[idPosition] == '\t'))
                {
                    ++idPosition;
                }

                if(response.compare(idPosition, 3, "100") == 0)
                {
                    size_t next = idPosition + 3;

                    if(next < response.size() &&
                        (response[next] == ',' || response[next] == '}'))
                    {
                        received = true;
                        break;
                    }
                }
            }
        }

        response.clear();
    }

    if(!received)
    {
        m_LastError = "Не получен ответ JavaScript от браузера";
        Cleanup();
        return false;
    }

    if(response.find("\"exceptionDetails\"") != std::string::npos)
    {
        m_LastError =
            "Ошибка выполнения JavaScript: " + response.substr(0, 2000);

        Cleanup();
        return false;
    }

    result = JsonString(response, "value");

    if(result.empty())
    {
        m_LastError =
            "JavaScript вернул пустой результат. CDP: " +
            response.substr(0, 1000);

        Cleanup();
        return false;
    }

    m_LastError.clear();

    Cleanup();
    return true;
}
bool GoogleAI::CaptureScreenshot(
    const BrowserTarget &target,
    int x,
    int y,
    int width,
    int height,
    std::string &result
)
{
    result.clear();

    if(!m_Connected)
    {
        m_LastError = "Сначала подключитесь к браузеру";
        return false;
    }

    if(target.webSocketDebuggerUrl.empty() || width <= 0 || height <= 0)
    {
        m_LastError = "Некорректные параметры скриншота";
        return false;
    }

    size_t pathPosition = target.webSocketDebuggerUrl.find("/devtools/");

    if(pathPosition == std::string::npos)
    {
        m_LastError = "Некорректный WebSocket URL";
        return false;
    }

    std::wstring path = Utf8ToWide(
        target.webSocketDebuggerUrl.substr(pathPosition)
    );

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать WebSocket-сессию";
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 30000);

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к браузеру";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать WebSocket-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSetOption(
        request,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
        nullptr,
        0
    ))
    {
        m_LastError = "Не удалось включить WebSocket";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) || !WinHttpReceiveResponse(request, nullptr))
    {
        m_LastError = "Не удалось выполнить WebSocket handshake";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(request, 0);
    WinHttpCloseHandle(request);

    if(!websocket)
    {
        m_LastError = "Не удалось открыть WebSocket";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    auto Cleanup = [&]()
    {
        WinHttpWebSocketClose(
            websocket,
            WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
            nullptr,
            0
        );

        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
    };

    const std::string command =
        "{\"id\":101,\"method\":\"Page.captureScreenshot\","
        "\"params\":{\"format\":\"png\",\"fromSurface\":true,"
        "\"captureBeyondViewport\":false,\"clip\":{"
        "\"x\":" + std::to_string(x) +
        ",\"y\":" + std::to_string(y) +
        ",\"width\":" + std::to_string(width) +
        ",\"height\":" + std::to_string(height) +
        ",\"scale\":1}}}";

    DWORD sendResult = WinHttpWebSocketSend(
        websocket,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char *>(command.data()),
        static_cast<DWORD>(command.size())
    );

    if(sendResult != NO_ERROR)
    {
        m_LastError = "Не удалось отправить команду скриншота";
        Cleanup();
        return false;
    }

    std::string response;
    bool received = false;

    for(int attempt = 0; attempt < 100; ++attempt)
    {
        char buffer[16384];
        DWORD bytesRead = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

        DWORD receiveResult = WinHttpWebSocketReceive(
            websocket,
            buffer,
            sizeof(buffer),
            &bytesRead,
            &bufferType
        );

        if(receiveResult != NO_ERROR)
            break;

        response.append(buffer, bytesRead);

        while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
        {
            receiveResult = WinHttpWebSocketReceive(
                websocket,
                buffer,
                sizeof(buffer),
                &bytesRead,
                &bufferType
            );

            if(receiveResult != NO_ERROR)
                break;

            response.append(buffer, bytesRead);
        }

        if(receiveResult != NO_ERROR)
            break;

        size_t idPosition = response.find("\"id\"");

        if(idPosition != std::string::npos)
        {
            idPosition = response.find(':', idPosition + 4);

            if(idPosition != std::string::npos)
            {
                ++idPosition;

                while(idPosition < response.size() &&
                    (response[idPosition] == ' ' ||
                     response[idPosition] == '\t'))
                {
                    ++idPosition;
                }

                if(response.compare(idPosition, 3, "101") == 0)
                {
                    size_t next = idPosition + 3;

                    if(next < response.size() &&
                        (response[next] == ',' || response[next] == '}'))
                    {
                        received = true;
                        break;
                    }
                }
            }
        }

        response.clear();
    }

    if(!received)
    {
        m_LastError = "Не получен скриншот от браузера";
        Cleanup();
        return false;
    }

    if(response.find("\"error\"") != std::string::npos)
    {
        m_LastError = "Ошибка Page.captureScreenshot: " +
            response.substr(0, 1000);
        Cleanup();
        return false;
    }

    result = JsonString(response, "data");

    if(result.empty())
    {
        m_LastError = "Браузер вернул пустое изображение";
        Cleanup();
        return false;
    }

    m_LastError.clear();
    Cleanup();
    return true;
}

bool GoogleAI::AttachFile(
    const BrowserTarget &target,
    const std::string &filePath
)
{
    if(!m_Connected)
    {
        m_LastError = "Сначала подключитесь к браузеру";
        return false;
    }

    if(target.webSocketDebuggerUrl.empty())
    {
        m_LastError = "У вкладки отсутствует WebSocket URL";
        return false;
    }

    std::wstring widePath = Utf8ToWide(filePath);

    if(widePath.empty() || !FileExists(widePath))
    {
        m_LastError = "Файл не найден: " + filePath;
        return false;
    }

    std::string menuResult;

    const std::string openMenuScript = R"JS(
(async () => {
    const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
    const selector = 'button[aria-label="Добавить файлы"] input[type="file"]';

    if(document.querySelector(selector))
        return 'READY';

    const toolbar = document.querySelector(
        'button[aria-label="Добавьте файлы, инструменты и выберите модель"]'
    );

    if(!toolbar)
        return 'TOOLBAR_NOT_FOUND';

    toolbar.click();

    for(let i = 0; i < 30; ++i)
    {
        if(document.querySelector(selector))
            return 'READY';

        await wait(200);
    }

    return 'FILE_INPUT_NOT_FOUND';
})()
)JS";

    if(!EvaluateJs(target, openMenuScript, menuResult))
        return false;

    if(menuResult != "READY")
    {
        m_LastError = menuResult == "TOOLBAR_NOT_FOUND"
            ? "Не найдена кнопка добавления файлов"
            : "Не появилось поле выбора обычных файлов";
        return false;
    }

    size_t pathPosition = target.webSocketDebuggerUrl.find("/devtools/");

    if(pathPosition == std::string::npos)
    {
        m_LastError = "Некорректный WebSocket URL";
        return false;
    }

    std::wstring path = Utf8ToWide(
        target.webSocketDebuggerUrl.substr(pathPosition)
    );

    HINTERNET session = WinHttpOpen(
        L"AI-Agent",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );

    if(!session)
    {
        m_LastError = "Не удалось создать WebSocket-сессию";
        return false;
    }

    WinHttpSetTimeouts(session, 5000, 5000, 5000, 30000);

    HINTERNET connection = WinHttpConnect(
        session,
        L"127.0.0.1",
        BROWSER_PORT,
        0
    );

    if(!connection)
    {
        m_LastError = "Не удалось подключиться к браузеру";
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = WinHttpOpenRequest(
        connection,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0
    );

    if(!request)
    {
        m_LastError = "Не удалось создать WebSocket-запрос";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    if(!WinHttpSetOption(
        request,
        WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
        nullptr,
        0
    ) || !WinHttpSendRequest(
        request,
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0
    ) || !WinHttpReceiveResponse(request, nullptr))
    {
        m_LastError = "Не удалось выполнить WebSocket handshake";
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(request, 0);
    WinHttpCloseHandle(request);

    if(!websocket)
    {
        m_LastError = "Не удалось открыть WebSocket";
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return false;
    }

    auto Cleanup = [&]()
    {
        WinHttpWebSocketClose(
            websocket,
            WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS,
            nullptr,
            0
        );

        WinHttpCloseHandle(websocket);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
    };

    auto SendCommand = [&](const std::string &command)
    {
        return WinHttpWebSocketSend(
            websocket,
            WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char *>(command.data()),
            static_cast<DWORD>(command.size())
        ) == NO_ERROR;
    };

    auto WaitResponse = [&](int id, std::string &response)
    {
        for(int attempt = 0; attempt < 100; ++attempt)
        {
            std::string message;
            char buffer[16384];
            DWORD bytesRead = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType;

            DWORD receiveResult = WinHttpWebSocketReceive(
                websocket,
                buffer,
                sizeof(buffer),
                &bytesRead,
                &bufferType
            );

            if(receiveResult != NO_ERROR)
                return false;

            message.append(buffer, bytesRead);

            while(bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
            {
                receiveResult = WinHttpWebSocketReceive(
                    websocket,
                    buffer,
                    sizeof(buffer),
                    &bytesRead,
                    &bufferType
                );

                if(receiveResult != NO_ERROR)
                    return false;

                message.append(buffer, bytesRead);
            }

            const std::string head = "{\"id\":" + std::to_string(id);

            if(message.compare(0, head.size(), head) == 0 &&
                message.size() > head.size() &&
                (message[head.size()] == ',' || message[head.size()] == '}'))
            {
                response = std::move(message);
                return true;
            }
        }

        return false;
    };

    std::string response;

    if(!SendCommand(
        "{\"id\":1,\"method\":\"DOM.getDocument\","
        "\"params\":{\"depth\":-1}}"
    ) || !WaitResponse(1, response))
    {
        m_LastError = "Не удалось получить DOM документа";
        Cleanup();
        return false;
    }

    size_t rootPosition = response.find("\"nodeId\"");

    if(rootPosition == std::string::npos)
    {
        m_LastError = "CDP не вернул корневой nodeId";
        Cleanup();
        return false;
    }

    rootPosition = response.find(':', rootPosition);

    if(rootPosition == std::string::npos)
    {
        m_LastError = "Некорректный ответ DOM.getDocument";
        Cleanup();
        return false;
    }

    long rootNodeId = strtol(response.c_str() + rootPosition + 1, nullptr, 10);

    if(rootNodeId <= 0)
    {
        m_LastError = "Некорректный корневой nodeId";
        Cleanup();
        return false;
    }

    const std::string selector =
        "button[aria-label=\"Добавить файлы\"] input[type=\"file\"]";

    const std::string queryCommand =
        "{\"id\":2,\"method\":\"DOM.querySelector\","
        "\"params\":{\"nodeId\":" + std::to_string(rootNodeId) +
        ",\"selector\":\"" + JsonEscape(selector) + "\"}}";

    if(!SendCommand(queryCommand) || !WaitResponse(2, response))
    {
        m_LastError = "Не удалось найти поле загрузки файла";
        Cleanup();
        return false;
    }

    size_t nodePosition = response.find("\"nodeId\"");

    if(nodePosition == std::string::npos)
    {
        m_LastError = "CDP не вернул nodeId поля загрузки";
        Cleanup();
        return false;
    }

    nodePosition = response.find(':', nodePosition);

    if(nodePosition == std::string::npos)
    {
        m_LastError = "Некорректный ответ DOM.querySelector";
        Cleanup();
        return false;
    }

    long fileNodeId = strtol(response.c_str() + nodePosition + 1, nullptr, 10);

    if(fileNodeId <= 0)
    {
        m_LastError = "Поле обычной загрузки файлов не найдено";
        Cleanup();
        return false;
    }

    const std::string setFilesCommand =
        "{\"id\":3,\"method\":\"DOM.setFileInputFiles\","
        "\"params\":{\"nodeId\":" + std::to_string(fileNodeId) +
        ",\"files\":[\"" + JsonEscape(filePath) + "\"]}}";

    if(!SendCommand(setFilesCommand) || !WaitResponse(3, response))
    {
        m_LastError = "Не удалось передать файл браузеру";
        Cleanup();
        return false;
    }

    if(response.find("\"error\"") != std::string::npos)
    {
        m_LastError = "Ошибка прикрепления файла: " + response.substr(0, 1000);
        Cleanup();
        return false;
    }

    Cleanup();

    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    m_LastError.clear();
    return true;
}
std::string GoogleAI::GetLastError() const
{
    return m_LastError;
}