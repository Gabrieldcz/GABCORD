#include "client/voice_note_cache.hpp"

#include "audio/soundboard.hpp"

#include <windows.h>

#include <algorithm>
#include <utility>

namespace velox {

VoiceNoteCache::~VoiceNoteCache() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
        jobs_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

VoiceNoteCache::Info VoiceNoteCache::Get(const std::string& id, const std::string& path) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        const auto it = entries_.find(id);
        if (it != entries_.end() && it->second.path == path) return it->second.info;
        if (entries_.size() >= 500) entries_.clear(); // ~100 KB; quem está na tela é medido de novo
        entries_[id] = Entry{path, Info{}};
    }
    Push({id, path, 0.0f, false});
    std::lock_guard<std::mutex> lk(mtx_);
    return entries_[id].info;
}

void VoiceNoteCache::RequestPlay(const std::string& id, const std::string& path, float start) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        play_wanted_ = id;
        has_playable_ = false;
        jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [](const Job& j) { return j.play; }), jobs_.end());
    }
    Push({id, path, start, true});
}

bool VoiceNoteCache::TakePlayable(Playable& out) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!has_playable_) return false;
    has_playable_ = false;
    play_wanted_.clear();
    out = std::move(playable_);
    playable_ = {};
    return true;
}

bool VoiceNoteCache::WaitingPlay(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return !id.empty() && play_wanted_ == id;
}

bool VoiceNoteCache::Busy() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return working_ || has_playable_ || !jobs_.empty();
}

void VoiceNoteCache::Push(Job job) {
    if (sync_) { Run(job); return; }
    std::lock_guard<std::mutex> lk(mtx_);
    if (job.play) jobs_.push_front(std::move(job)); // quem clicou não espera as ondinhas dos outros
    else jobs_.push_back(std::move(job));
    if (!worker_.joinable()) worker_ = std::thread(&VoiceNoteCache::WorkerMain, this);
    cv_.notify_one();
}

void VoiceNoteCache::Run(const Job& job) {
    DecodedVoiceNote d;
    bool ok = LoadVoiceNoteWavFile(job.path, d);
    if (!ok) {
        // Música, ou WAV num formato incomum: o Windows abre. Passou do limite de tempo, melhor o tocador do Windows
        // do que parar no meio
        std::string err;
        ok = DecodeAudioFileToMono48k(job.path, kChatMusicMaxMs, d.pcm_48k_mono, err, kChatMusicMaxBytes) &&
             d.pcm_48k_mono.size() < static_cast<size_t>(kChatMusicMaxMs) * 48u;
        if (ok) MeasureVoiceNote(d);
        else d = {};
    }
    std::lock_guard<std::mutex> lk(mtx_);
    const auto it = entries_.find(job.id);
    if (it != entries_.end() && it->second.path == job.path) {
        it->second.info.state = ok ? State::Ready : State::Failed;
        it->second.info.duration_ms = d.duration_ms;
        it->second.info.bars = d.waveform_bars;
    }
    if (job.play && play_wanted_ == job.id) {
        playable_ = Playable{job.id, std::move(d), job.start, ok};
        has_playable_ = true;
    }
}

void VoiceNoteCache::WorkerMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(mtx_);
            working_ = false;
            cv_.wait(lk, [&] { return stop_ || !jobs_.empty(); });
            if (stop_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
            working_ = true;
        }
        Run(job);
    }
}

} // namespace velox
