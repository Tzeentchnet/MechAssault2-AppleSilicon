// Imported scenario audio clips (kit/source/game/src/scenario/ma2_scenario_audio.cpp): parse_wav on the clip bytes from
// a shared .ma2map, then what ma2_scn_audio_play does with an accepted clip: CreateSourceVoice on the parsed format and
// SubmitSourceBuffer on the data (never started, so nothing plays). Without an audio device only the parse runs.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xaudio2.h>
#include <cstdint>
#include <cstring>
#include "fuzz_common.h"

#include "slice0.inc"

static IXAudio2 *g_xa;
static IXAudio2MasteringVoice *g_master;
static bool g_tried;

static int fuzz_one(const uint8_t *data, size_t size)
{
    if (size > 0xFFFFFFFFu) return 0;
    WAVEFORMATEX fmt; const uint8_t *pcm = nullptr; uint32_t bytes = 0;
    if (!parse_wav(data, (uint32_t)size, &fmt, &pcm, &bytes)) return 0;
    if (pcm < data || pcm + bytes > data + size) abort();   // the data chunk lies inside the clip
    if (!g_tried) {
        g_tried = true;
        const char *off = getenv("FUZZ_NO_AUDIO");
        if (!(off && *off) && SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE)) &&
            (FAILED(XAudio2Create(&g_xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(g_xa->CreateMasteringVoice(&g_master)))) {
            if (g_xa) g_xa->Release();
            g_xa = nullptr;
        }
    }
    if (!g_xa) return 0;
    IXAudio2SourceVoice *voice = nullptr;
    if (FAILED(g_xa->CreateSourceVoice(&voice, &fmt))) return 0;
    XAUDIO2_BUFFER buffer{};
    buffer.AudioBytes = bytes; buffer.pAudioData = pcm; buffer.Flags = XAUDIO2_END_OF_STREAM;
    voice->SubmitSourceBuffer(&buffer);
    voice->FlushSourceBuffers();
    voice->DestroyVoice();
    return 0;
}
