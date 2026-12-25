// OBS-Audioquelle: kompletter Windows-Sound außer einem Programm (Standard: Discord)
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <wrl/implements.h>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <obs-module.h>
#include <util/platform.h>

using Microsoft::WRL::ComPtr;
using namespace Microsoft::WRL;

OBS_DECLARE_MODULE()

struct Handler : RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase,
                              IActivateAudioInterfaceCompletionHandler> {
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~Handler() { CloseHandle(done); }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation *) override
    {
        SetEvent(done);
        return S_OK;
    }
};

struct Source {
    obs_source_t *source = nullptr;
    std::thread thread;
    std::atomic<bool> stop{false};
    std::mutex lock;
    std::wstring exe = L"Discord.exe";
};

// Hauptprozess des Programms suchen, 0 = läuft nicht
static DWORD findRoot(const std::wstring &exe)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    std::set<DWORD> ids;
    std::vector<PROCESSENTRY32W> matches;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, exe.c_str()) == 0) {
            ids.insert(e.th32ProcessID);
            matches.push_back(e);
        }
    }
    CloseHandle(snap);

    for (auto &m : matches)
        if (!ids.count(m.th32ParentProcessID)) return m.th32ProcessID;
    return 0;
}

static std::wstring currentExe(Source *s)
{
    std::lock_guard<std::mutex> g(s->lock);
    return s->exe;
}

// Nimmt auf, bis sich das Zielprogramm ändert oder ein Fehler auftritt
static HRESULT capture(Source *s, const std::wstring &exe, DWORD root)
{
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    // Läuft Discord nicht, wird nur OBS selbst ausgeschlossen
    params.ProcessLoopbackParams.TargetProcessId = root ? root : GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT prop{};
    prop.vt = VT_BLOB;
    prop.blob.cbSize = sizeof(params);
    prop.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

    auto handler = Make<Handler>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                             __uuidof(IAudioClient), &prop, handler.Get(), &op);
    if (FAILED(hr)) return hr;
    if (WaitForSingleObject(handler->done, 5000) != WAIT_OBJECT_0) return E_FAIL;

    HRESULT result = E_FAIL;
    ComPtr<IUnknown> unknown;
    hr = op->GetActivateResult(&result, &unknown);
    if (FAILED(hr)) return hr;
    if (FAILED(result)) return result;

    ComPtr<IAudioClient> client;
    hr = unknown.As(&client);
    if (FAILED(hr)) return hr;

    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = 48000;
    fmt.wBitsPerSample = 32;
    fmt.nBlockAlign = 8;
    fmt.nAvgBytesPerSec = 48000 * 8;

    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                            2000000, 0, &fmt, nullptr);
    if (FAILED(hr)) return hr;

    ComPtr<IAudioCaptureClient> reader;
    hr = client->GetService(IID_PPV_ARGS(&reader));
    if (FAILED(hr)) return hr;

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr = client->SetEventHandle(event);
    if (SUCCEEDED(hr)) hr = client->Start();

    ULONGLONG lastCheck = GetTickCount64();
    std::vector<float> silence;

    while (SUCCEEDED(hr) && !s->stop) {
        WaitForSingleObject(event, 100);

        UINT32 next = 0;
        while (SUCCEEDED(hr = reader->GetNextPacketSize(&next)) && next > 0) {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = reader->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;

            obs_source_audio audio{};
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                silence.assign(frames * 2, 0.0f);
                data = reinterpret_cast<BYTE *>(silence.data());
            }
            audio.data[0] = data;
            audio.frames = frames;
            audio.speakers = SPEAKERS_STEREO;
            audio.format = AUDIO_FORMAT_FLOAT;
            audio.samples_per_sec = 48000;
            audio.timestamp = os_gettime_ns() - frames * 1000000000ULL / 48000;
            obs_source_output_audio(s->source, &audio);

            reader->ReleaseBuffer(frames);
        }

        if (GetTickCount64() - lastCheck > 1000) {
            lastCheck = GetTickCount64();
            if (currentExe(s) != exe || findRoot(exe) != root) break;
        }
    }

    client->Stop();
    CloseHandle(event);
    return hr;
}

static void run(Source *s)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!s->stop) {
        std::wstring exe = currentExe(s);
        HRESULT hr = capture(s, exe, findRoot(exe));
        if (FAILED(hr)) {
            blog(LOG_WARNING, "[no-discord] Fehler 0x%08lX, neuer Versuch", hr);
            for (int i = 0; i < 20 && !s->stop; i++) Sleep(100);
        }
    }
    CoUninitialize();
}

static void update(void *data, obs_data_t *settings)
{
    auto s = static_cast<Source *>(data);
    const char *utf8 = obs_data_get_string(settings, "exe");
    wchar_t wide[MAX_PATH] = L"";
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, MAX_PATH);
    std::lock_guard<std::mutex> g(s->lock);
    s->exe = wide;
}

static void *create(obs_data_t *settings, obs_source_t *source)
{
    auto s = new Source();
    s->source = source;
    update(s, settings);
    s->thread = std::thread(run, s);
    return s;
}

static void destroy(void *data)
{
    auto s = static_cast<Source *>(data);
    s->stop = true;
    s->thread.join();
    delete s;
}

static const char *getName(void *)
{
    return "Desktop-Audio ohne Discord";
}

static void getDefaults(obs_data_t *settings)
{
    obs_data_set_default_string(settings, "exe", "Discord.exe");
}

static obs_properties_t *getProperties(void *)
{
    obs_properties_t *props = obs_properties_create();
    obs_properties_add_text(props, "exe", "Ausgeschlossenes Programm", OBS_TEXT_DEFAULT);
    return props;
}

bool obs_module_load(void)
{
    static obs_source_info info{};
    info.id = "no_discord_audio";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = getName;
    info.create = create;
    info.destroy = destroy;
    info.update = update;
    info.get_defaults = getDefaults;
    info.get_properties = getProperties;
    obs_register_source(&info);
    return true;
}
