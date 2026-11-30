/**
 * Audio - 音效模块
 * 使用 switch-libpulsar 从 qlaunch.bfsar 加载并播放 UI 音效
 */

#include "core/audio.hpp"
#include <cstdlib>
#include <switch.h>

struct SoundMapping {
    SoundEffect effect;  // 应用内音效类型
    const char* name;    // qlaunch 音效名称
};

constexpr SoundMapping SOUND_MAP[] = {
    {SoundEffect::Focus,      "SeGameIconFocus"},
    {SoundEffect::FocusLimit, "SeGameIconLimit"},
    {SoundEffect::Click,      "SeBtnDecide"},
    {SoundEffect::Warning,    "SeInsertError"},
    {SoundEffect::Enter,      "SeGameIconAdd"},
    {SoundEffect::Launch,     "SeGameIconDecide"},
};

Audio::Audio(bool muted)
    : m_muted(muted) {
    s_instance = this;

    for (int i = 0; i < static_cast<int>(SoundEffect::MAX); i++) {
        m_sounds[i] = PLSR_PLAYER_INVALID_SOUND;
    }

    if (PLSR_RC_FAILED(plsrPlayerInit())) return;

    if (R_FAILED(romfsMountDataStorageFromProgram(0x0100000000001000, "qlaunch"))) {
        plsrPlayerExit();
        return;
    }

    if (PLSR_RC_FAILED(plsrBFSAROpen("qlaunch:/sound/qlaunch.bfsar", &m_bfsar))) {
        romfsUnmount("qlaunch");
        plsrPlayerExit();
        return;
    }

    for (const auto& mapping : SOUND_MAP) {
        plsrPlayerLoadSoundByName(&m_bfsar, mapping.name, &m_sounds[static_cast<int>(mapping.effect)]);
    }

    plsrBFSARClose(&m_bfsar);
    romfsUnmount("qlaunch");

    m_init = true;
}

Audio::~Audio() {
    shutdown();
    if (s_instance == this) {
        s_instance = nullptr;
    }
}

void Audio::shutdown() {
    if (!m_init) return;
    m_muted = true;
    m_init = false;

    // 1. Stop any currently playing sound voices before shutting down audren
    for (int i = 0; i < static_cast<int>(SoundEffect::MAX); i++) {
        if (m_sounds[i] != PLSR_PLAYER_INVALID_SOUND) {
            plsrPlayerStop(m_sounds[i]);
        }
    }

    // 2. Wait two audren frames so the DSP finishes processing the stop commands
    audrenWaitFrame();
    audrenWaitFrame();

    // 3. Close audrv/audren FIRST so Horizon OS unmaps all DMA mempools atomically.
    //    (switch-libpulsar's plsrPlayerFree() calls free(mempool) immediately after
    //    audrvMemPoolDetach() without audrenWaitFrame(), causing a Switch exit crash
    //    whenever a sound such as SoundEffect::Enter was recently played.)
    plsrPlayerExit();

    // 4. Now that audren is closed and no mempool is DSP-mapped, free heap buffers safely
    for (int i = 0; i < static_cast<int>(SoundEffect::MAX); i++) {
        if (m_sounds[i] != PLSR_PLAYER_INVALID_SOUND) {
            auto* sound = const_cast<PLSR_PlayerSound*>(m_sounds[i]);
            unsigned int chCount = sound->channelCount;
            if (chCount > PLSR_PLAYER_SINK_CHANNELS) chCount = PLSR_PLAYER_SINK_CHANNELS;
            for (unsigned int c = 0; c < chCount; c++) {
                if (sound->channels[c].mempool != nullptr) {
                    std::free(sound->channels[c].mempool);
                    sound->channels[c].mempool = nullptr;
                }
            }
            std::free(sound);
            m_sounds[i] = PLSR_PLAYER_INVALID_SOUND;
        }
    }
}

void Audio::play(SoundEffect effect) {
    if (m_muted || !m_init) return;
    int index = static_cast<int>(effect);
    if (index < 0 || index >= static_cast<int>(SoundEffect::MAX)) return;
    if (m_sounds[index] == PLSR_PLAYER_INVALID_SOUND) return;
    plsrPlayerPlay(m_sounds[index]);
}
