#include "recording.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

#include "core_bridge.hpp"
#include "i18n.hpp"
#include "process.hpp"
#include "sources.hpp"

namespace nbtvgui {

namespace {

std::uint16_t le16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::string lowercase_extension(const std::string& path) {
    const std::size_t dot = path.find_last_of("./\\");
    if (dot == std::string::npos || path[dot] != '.' || dot + 1 >= path.size()) return {};
    std::string extension = path.substr(dot + 1);
    for (char& c : extension) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return extension;
}

bool is_wav(const std::string& path) {
    const std::string extension = lowercase_extension(path);
    return extension == "wav" || extension == "wave";
}

bool digits_at(const std::string& text, std::size_t at, std::size_t count) {
    if (at + count > text.size()) return false;
    for (std::size_t i = at; i < at + count; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return true;
}

int number_at(const std::string& text, std::size_t at, std::size_t count) {
    int value = 0;
    for (std::size_t i = at; i < at + count; ++i) value = value * 10 + (text[i] - '0');
    return value;
}

/// 合理的日期與時刻（2 月 30 日這種不算）
bool valid_time(int year, int month, int day, int hour, int minute, int second) {
    if (year < 2000 || year > 2099 || month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59) return false;
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return day >= 1 && day <= days[month - 1] + (month == 2 && leap ? 1 : 0);
}

/// 公曆的年月日 → 1970-01-01 起的天數（UTC，不靠時區的設定）
std::int64_t days_from_civil(int year, int month, int day) {
    year -= month <= 2 ? 1 : 0;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const int yoe = year - era * 400;
    const int doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + doe - 719468;
}

/// WAV 的檔頭：16 kHz、單聲道、16 位元，count 個取樣。
std::vector<std::uint8_t> wav_header(std::int64_t count, int rate) {
    std::vector<std::uint8_t> header;
    const auto put32 = [&header](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) header.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    const auto put16 = [&header](std::uint16_t v) {
        header.push_back(static_cast<std::uint8_t>(v));
        header.push_back(static_cast<std::uint8_t>(v >> 8));
    };
    const auto tag = [&header](const char* text) { header.insert(header.end(), text, text + 4); };
    const std::uint32_t bytes = static_cast<std::uint32_t>(count * 2);
    tag("RIFF");
    put32(36 + bytes);
    tag("WAVE");
    tag("fmt ");
    put32(16);
    put16(1);
    put16(1);
    put32(static_cast<std::uint32_t>(rate));
    put32(static_cast<std::uint32_t>(rate * 2));
    put16(2);
    put16(16);
    tag("data");
    put32(bytes);
    return header;
}

}  // namespace

// ---------------------------------------------------------------- RecordingReader

const std::vector<std::string>& RecordingReader::extensions() {
    static const std::vector<std::string> list = {"wav", "wave", "flac", "mp3", "m4a", "aac", "ogg", "oga", "opus", "aif", "aiff", "aifc", "caf", "wma"};
    return list;
}

bool RecordingReader::is_recording(const std::string& path) {
    const std::string extension = lowercase_extension(path);
    return !extension.empty() && std::find(extensions().begin(), extensions().end(), extension) != extensions().end();
}

std::vector<std::string> RecordingReader::files(const std::vector<std::string>& selection) { return collect_files(selection, is_recording); }

std::optional<double> RecordingReader::start_time_from_name(const std::string& name) {
    const auto digit = [&name](std::size_t at) { return at < name.size() && name[at] >= '0' && name[at] <= '9'; };
    // 網路 SDR：「2026-11-25T12_48_26Z」（UTC；時分秒之間也可能是冒號）
    for (std::size_t i = 0; i + 20 <= name.size(); ++i) {
        if (!digits_at(name, i, 4) || name[i + 4] != '-' || !digits_at(name, i + 5, 2) || name[i + 7] != '-' || !digits_at(name, i + 8, 2) || name[i + 10] != 'T' ||
            !digits_at(name, i + 11, 2) || (name[i + 13] != '_' && name[i + 13] != ':') || !digits_at(name, i + 14, 2) || (name[i + 16] != '_' && name[i + 16] != ':') ||
            !digits_at(name, i + 17, 2) || name[i + 19] != 'Z') {
            continue;
        }
        const int year = number_at(name, i, 4), month = number_at(name, i + 5, 2), day = number_at(name, i + 8, 2);
        const int hour = number_at(name, i + 11, 2), minute = number_at(name, i + 14, 2), second = number_at(name, i + 17, 2);
        if (!valid_time(year, month, day, hour, minute, second)) continue;
        return static_cast<double>(days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second);
    }
    // 電台的 SD 卡：「20261127_113349」（當地時間；前後不能再接著數字）
    for (std::size_t i = 0; i + 15 <= name.size(); ++i) {
        if ((i > 0 && digit(i - 1)) || !digits_at(name, i, 8) || (name[i + 8] != '_' && name[i + 8] != '-') || !digits_at(name, i + 9, 6) || digit(i + 15)) continue;
        const int year = number_at(name, i, 4), month = number_at(name, i + 4, 2), day = number_at(name, i + 6, 2);
        const int hour = number_at(name, i + 9, 2), minute = number_at(name, i + 11, 2), second = number_at(name, i + 13, 2);
        if (!valid_time(year, month, day, hour, minute, second)) continue;
        std::tm local{};
        local.tm_year = year - 1900;
        local.tm_mon = month - 1;
        local.tm_mday = day;
        local.tm_hour = hour;
        local.tm_min = minute;
        local.tm_sec = second;
        local.tm_isdst = -1;   // 夏令時間由系統判斷
        const std::time_t seconds = std::mktime(&local);
        if (seconds == static_cast<std::time_t>(-1)) continue;
        return static_cast<double>(seconds);
    }
    return std::nullopt;
}

RecordingReader::RecordingReader() = default;

RecordingReader::~RecordingReader() { close(); }

void RecordingReader::close() {
    if (file_ != nullptr) SDL_CloseIO(file_);
    file_ = nullptr;
    if (resampler_ != nullptr) SDL_DestroyAudioStream(resampler_);
    resampler_ = nullptr;
    process_.reset();   // 還在跑的 ffmpeg 一起結束
}

std::function<void(const std::string& path)> RecordingReader::debug_before_open;

bool RecordingReader::open(const std::string& path, std::string* error) {
    if (debug_before_open) debug_before_open(path);
    close();
    ended_ = false;
    frames_read_ = samples_out_ = 0;
    std::string reason;
    if (is_wav(path) && open_wav(path, &reason)) return true;
    // 不是 WAV，或是程式自己讀不了的 WAV（ADPCM、μ-law 這類壓縮過的）：交給 ffmpeg
    close();
    if (!FileSource::ffmpeg_available()) {
        if (error) *error = is_wav(path) && !reason.empty() ? reason : L("這種聲音檔要有 ffmpeg 才讀得了（WAV 不必）");
        return false;
    }
    return open_ffmpeg(path, error);
}

bool RecordingReader::open_wav(const std::string& path, std::string* error) {
    const std::string unreadable = L("讀不懂這個檔案裡的聲音");
    file_ = SDL_IOFromFile(path.c_str(), "rb");
    if (file_ == nullptr) {
        if (error) *error = SDL_GetError();
        return false;
    }
    const Sint64 size = SDL_GetIOSize(file_);
    std::uint8_t header[12];
    if (size < 44 || SDL_ReadIO(file_, header, 12) != 12 || std::memcmp(header, "RIFF", 4) != 0 || std::memcmp(header + 8, "WAVE", 4) != 0) {
        if (error) *error = unreadable;
        return false;
    }
    // 一塊一塊找「fmt 」（格式）與「data」（聲音）
    bool have_format = false;
    std::int64_t data_at = -1, data_bytes = 0;
    std::int64_t position = 12;
    while (position + 8 <= size) {
        std::uint8_t chunk[8];
        if (SDL_SeekIO(file_, position, SDL_IO_SEEK_SET) < 0 || SDL_ReadIO(file_, chunk, 8) != 8) break;
        const std::uint32_t length = le32(chunk + 4);
        if (std::memcmp(chunk, "fmt ", 4) == 0 && length >= 16) {
            std::uint8_t format[40] = {};
            const std::size_t wanted = std::min<std::uint32_t>(length, 40);
            if (SDL_ReadIO(file_, format, wanted) != wanted) break;
            int tag = le16(format);
            channels_ = le16(format + 2);
            rate_ = static_cast<int>(le32(format + 4));
            bits_ = le16(format + 14);
            if (tag == 0xFFFE && wanted >= 26) tag = le16(format + 24);   // WAVE_FORMAT_EXTENSIBLE：真正的格式在子格式的開頭
            format_ = tag;
            have_format = true;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            data_at = position + 8;
            const std::int64_t rest = size - data_at;
            // 錄到一半就斷電的檔案，長度欄位沒有寫好：讀到檔案結尾為止
            data_bytes = (length == 0 || length == 0xFFFFFFFFu || static_cast<std::int64_t>(length) > rest) ? rest : static_cast<std::int64_t>(length);
            if (have_format) break;
        }
        if (length == 0xFFFFFFFFu) break;
        position += 8 + static_cast<std::int64_t>(length) + (length & 1);
    }
    const bool integer = format_ == 1 && (bits_ == 8 || bits_ == 16 || bits_ == 24 || bits_ == 32);
    const bool floating = format_ == 3 && (bits_ == 32 || bits_ == 64);
    if (!have_format || data_at < 0 || (!integer && !floating) || channels_ < 1 || channels_ > 64 || rate_ < 1000 || rate_ > 768000) {
        if (error) *error = unreadable;
        return false;
    }
    frames_total_ = data_bytes / (channels_ * bits_ / 8);
    duration_ = static_cast<double>(frames_total_) / rate_;
    if (SDL_SeekIO(file_, data_at, SDL_IO_SEEK_SET) < 0) {
        if (error) *error = SDL_GetError();
        return false;
    }
    if (rate_ != kSampleRate) {
        const SDL_AudioSpec from{SDL_AUDIO_F32, 1, rate_}, to{SDL_AUDIO_F32, 1, kSampleRate};
        resampler_ = SDL_CreateAudioStream(&from, &to);
        if (resampler_ == nullptr) {
            if (error) *error = SDL_GetError();
            return false;
        }
    }
    return true;
}

bool RecordingReader::open_ffmpeg(const std::string& path, std::string* error) {
    duration_ = media_duration(path);
    rate_ = channels_ = 0;
    Process::Options options;
    options.args = {FileSource::ffmpeg_path(), "-nostdin", "-v", "error", "-i", path, "-vn", "-ac", "1", "-ar", std::to_string(kSampleRate), "-f", "f32le", "-"};
    options.pipe_stdout = true;
    std::string reason;
    process_ = Process::spawn(options, &reason);
    if (!process_) {
        if (error) *error = reason;
        return false;
    }
    return true;
}

double RecordingReader::progress() const {
    if (process_) return duration_ > 0 ? std::min(1.0, static_cast<double>(samples_out_) / (duration_ * kSampleRate)) : 0.0;
    return frames_total_ > 0 ? std::min(1.0, static_cast<double>(frames_read_) / static_cast<double>(frames_total_)) : 1.0;
}

bool RecordingReader::read_wav(std::vector<float>& mono, std::string* error) {
    const int bytes = bits_ / 8, frame_bytes = channels_ * bytes;
    const std::int64_t frames = std::min<std::int64_t>(std::max(256, rate_ / 4), frames_total_ - frames_read_);
    if (frames <= 0) return false;
    raw_.resize(static_cast<std::size_t>(frames * frame_bytes));
    const std::size_t got = SDL_ReadIO(file_, raw_.data(), raw_.size());
    const std::int64_t whole = static_cast<std::int64_t>(got) / frame_bytes;
    if (whole <= 0) {
        if (SDL_GetIOStatus(file_) == SDL_IO_STATUS_ERROR && error) *error = SDL_GetError();
        return false;
    }
    mono.resize(static_cast<std::size_t>(whole));
    const float scale = 1.0f / static_cast<float>(channels_);
    const std::uint8_t* p = raw_.data();
    for (std::int64_t i = 0; i < whole; ++i) {
        float sum = 0;
        for (int c = 0; c < channels_; ++c, p += bytes) {
            if (format_ == 3) {
                if (bits_ == 32) {
                    const std::uint32_t u = le32(p);
                    float v;
                    std::memcpy(&v, &u, 4);
                    sum += v;
                } else {
                    const std::uint64_t u = static_cast<std::uint64_t>(le32(p)) | (static_cast<std::uint64_t>(le32(p + 4)) << 32);
                    double v;
                    std::memcpy(&v, &u, 8);
                    sum += static_cast<float>(v);
                }
            } else if (bits_ == 8) {
                sum += (static_cast<float>(p[0]) - 128.0f) / 128.0f;   // 8 位元的 WAV 是無號的
            } else if (bits_ == 16) {
                sum += static_cast<float>(static_cast<std::int16_t>(le16(p))) / 32768.0f;
            } else if (bits_ == 24) {
                const std::int32_t v = static_cast<std::int32_t>((static_cast<std::uint32_t>(p[0]) << 8) | (static_cast<std::uint32_t>(p[1]) << 16) | (static_cast<std::uint32_t>(p[2]) << 24)) >> 8;
                sum += static_cast<float>(v) / 8388608.0f;
            } else {
                sum += static_cast<float>(static_cast<double>(static_cast<std::int32_t>(le32(p))) / 2147483648.0);
            }
        }
        // 非有限值（壞掉的浮點檔）當成 0，和核心的做法一樣
        const float v = sum * scale;
        mono[static_cast<std::size_t>(i)] = std::isfinite(v) ? v : 0.0f;
    }
    frames_read_ += whole;
    return true;
}

bool RecordingReader::read_ffmpeg(std::vector<float>& mono, std::string* error) {
    SDL_IOStream* out = process_ ? process_->out() : nullptr;
    if (out == nullptr) return false;
    // 前面放上一次剩下、還不滿一個取樣的那幾個位元組，後面接著讀 0.25 秒（管線是非阻塞的：還沒有資料就等一下再讀）
    std::vector<std::uint8_t> buffer(carry_.begin(), carry_.end());
    std::size_t have = buffer.size();
    buffer.resize(have + static_cast<std::size_t>(kSampleRate / 4) * sizeof(float));
    bool at_end = false;
    while (have < buffer.size()) {
        const std::size_t n = SDL_ReadIO(out, buffer.data() + have, buffer.size() - have);
        if (n > 0) {
            have += n;
            continue;
        }
        if (SDL_GetIOStatus(out) == SDL_IO_STATUS_NOT_READY) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        at_end = true;   // ffmpeg 讀完（或出錯）了
        break;
    }
    const std::size_t floats = have / sizeof(float);
    mono.resize(floats);
    for (std::size_t i = 0; i < floats; ++i) {
        const std::uint32_t u = le32(buffer.data() + i * sizeof(float));
        float v;
        std::memcpy(&v, &u, 4);
        mono[i] = std::isfinite(v) ? v : 0.0f;
    }
    carry_.assign(buffer.begin() + static_cast<std::ptrdiff_t>(floats * sizeof(float)), buffer.begin() + static_cast<std::ptrdiff_t>(have));
    if (at_end && samples_out_ == 0 && floats == 0 && error) *error = L("讀不懂這個檔案裡的聲音");
    return !at_end || floats > 0;
}

bool RecordingReader::next(std::vector<float>& out, std::string* error) {
    out.clear();
    if (ended_) return false;
    mono_.clear();
    std::string reason;
    const bool more = process_ ? read_ffmpeg(mono_, &reason) : read_wav(mono_, &reason);
    if (!mono_.empty()) {
        if (resampler_ != nullptr) {
            SDL_PutAudioStreamData(resampler_, mono_.data(), static_cast<int>(mono_.size() * sizeof(float)));
        } else {
            out = mono_;
        }
    }
    if (!more) {
        ended_ = true;
        if (resampler_ != nullptr) SDL_FlushAudioStream(resampler_);   // 濾波器裡剩下的那一小段也吐出來
        if (!reason.empty() && error) *error = reason;
    }
    if (resampler_ != nullptr) {
        const int available = SDL_GetAudioStreamAvailable(resampler_);
        if (available > 0) {
            out.resize(static_cast<std::size_t>(available) / sizeof(float));
            const int got = SDL_GetAudioStreamData(resampler_, out.data(), static_cast<int>(out.size() * sizeof(float)));
            out.resize(got > 0 ? static_cast<std::size_t>(got) / sizeof(float) : 0);
        }
    }
    samples_out_ += static_cast<std::int64_t>(out.size());
    if (!more && process_) {
        process_->wait(2);
        process_.reset();
    }
    return more || !out.empty();
}

// ---------------------------------------------------------------- SpeechTrack

SpeechDirectory::SpeechDirectory() {
    static std::atomic<unsigned> counter{0};
    std::error_code error;
    const auto folder = std::filesystem::temp_directory_path(error);
    if (error) return;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto dir = folder / ("nbtv-speech-" + std::to_string(stamp) + "-" + std::to_string(counter++));
        if (std::filesystem::create_directory(dir, error)) {
#ifndef _WIN32
            std::filesystem::permissions(dir, std::filesystem::perms::owner_all, error);
            if (error) { std::filesystem::remove(dir, error); return; }
#endif
            const auto name = dir.u8string();
            path_.assign(name.begin(), name.end());
            return;
        }
        if (error && error != std::errc::file_exists) return;
    }
}

SpeechDirectory::~SpeechDirectory() { if (!path_.empty()) SDL_RemovePath(path_.c_str()); }

std::string SpeechDirectory::file(const std::string& name) const { return path_.empty() ? "" : path_ + "/" + name; }

class SpeechPage {
public:
    static constexpr std::int64_t length = SpeechTrack::kRate * 30;
    SpeechPage(std::shared_ptr<SpeechDirectory> dir, std::int64_t index)
        : start(index * length), directory_(std::move(dir)), path_(directory_->file(std::to_string(index) + ".pcm")) {}
    ~SpeechPage() {
        close_writer();
        if (!path_.empty()) SDL_RemovePath(path_.c_str());
    }
    void close_writer() {
        std::lock_guard lock(mutex_);
        if (file_) { SDL_CloseIO(file_); file_ = nullptr; }
    }
    // Received intervals are recorded independently of amplitude; even a decoded silent
    // block is received audio. Missing intervals are never mistaken for decoded silence.
    bool write(std::int64_t position, std::span<const std::int16_t> pcm) {
        std::lock_guard lock(mutex_);
        if (!file_ && !path_.empty()) file_ = SDL_IOFromFile(path_.c_str(), ranges_.empty() ? "w+b" : "r+b");
        if (!file_ || SDL_SeekIO(file_, 2 * (position - start), SDL_IO_SEEK_SET) < 0 ||
            SDL_WriteIO(file_, pcm.data(), pcm.size_bytes()) != pcm.size_bytes()) return false;
        const auto end = position + static_cast<std::int64_t>(pcm.size());
        auto first = std::lower_bound(ranges_.begin(), ranges_.end(), position,
                                      [](const auto& span, auto pos) { return span.second < pos; });
        if (first == ranges_.end() || first->first > end) ranges_.insert(first, {position, end});
        else {
            first->first = std::min(position, first->first);
            first->second = std::max(end, first->second);
            while (first + 1 != ranges_.end() && (first + 1)->first <= first->second) {
                first->second = std::max(first->second, (first + 1)->second);
                ranges_.erase(first + 1);
            }
        }
        return true;
    }
    bool has_audio(std::int64_t begin, std::int64_t end) const {
        std::lock_guard lock(mutex_);
        return begin < end && std::any_of(ranges_.begin(), ranges_.end(), [&](const auto& r) { return begin < r.second && r.first < end; });
    }
    bool read(std::int64_t begin, std::span<std::int16_t> pcm) const {
        std::lock_guard lock(mutex_);
        if (ranges_.empty() || begin >= ranges_.back().second) return true;
        const auto n = std::min<std::int64_t>(pcm.size(), ranges_.back().second - begin);
        auto* in = file_ ? file_ : SDL_IOFromFile(path_.c_str(), "rb");
        if (!in) return false;
        const auto bytes = static_cast<std::size_t>(n) * 2;
        const bool ok = SDL_SeekIO(in, (begin - start) * 2, SDL_IO_SEEK_SET) >= 0 && SDL_ReadIO(in, pcm.data(), bytes) == bytes;
        if (!file_) SDL_CloseIO(in);
        return ok;
    }
    const std::int64_t start;
private:
    std::shared_ptr<SpeechDirectory> directory_;
    std::string path_;
    mutable std::mutex mutex_;
    SDL_IOStream* file_ = nullptr;
    std::vector<std::pair<std::int64_t, std::int64_t>> ranges_;
};

bool SpeechWindow::has_audio(std::int64_t samples) const {
    const auto end = start + std::min(samples, count);
    return std::any_of(pages.begin(), pages.end(), [&](const auto& p) { return p->has_audio(start, end); });
}

bool SpeechWindow::read(std::int64_t offset, std::span<std::int16_t> pcm) const {
    std::fill(pcm.begin(), pcm.end(), 0);
    const auto begin = start + offset;
    const auto end = start + std::min(count, offset + static_cast<std::int64_t>(pcm.size()));
    for (const auto& p : pages) {
        const auto first = std::max(begin, p->start), last = std::min(end, p->start + SpeechPage::length);
        if (first < last && !p->read(first, pcm.subspan(first - begin, last - first))) return false;
    }
    return true;
}

std::shared_ptr<SpeechPage> SpeechTrack::page(std::int64_t index) {
    auto& p = pages_[index];
    if (!p) {
        if (!directory_) directory_ = std::make_shared<SpeechDirectory>();
        p = std::make_shared<SpeechPage>(directory_, index);
    }
    return p;
}

SpeechTrack::~SpeechTrack() { finish(); }

void SpeechTrack::finish() {
    if (writing_) writing_->close_writer();
    writing_.reset();
}

void SpeechTrack::advance(std::int64_t radio_end) {
    if (keep_all_) return;
    const auto oldest = radio_end / 3 / SpeechPage::length - 3;
    pages_.erase(pages_.begin(), pages_.lower_bound(oldest));
}

SpeechWindow SpeechTrack::window(double start_seconds, double seconds) {
    SpeechWindow w;
    w.start = std::llround(start_seconds * kRate);
    w.count = std::max<std::int64_t>(1, std::llround(seconds * kRate));
    for (auto i = std::max<std::int64_t>(0, w.start) / SpeechPage::length; i * SpeechPage::length < w.start + w.count; ++i)
        w.pages.push_back(page(i));
    return w;
}

void SpeechTrack::append(const std::vector<float>& decoded, std::int64_t input_end, int delay) {
    if (decoded.empty()) return;
    std::vector<std::int16_t> pcm;
    pcm.reserve((decoded.size() + 2) / 3);
    for (std::size_t i = 0; i < decoded.size(); i += 3) {
        const float v = std::clamp(decoded[i], -1.0f, 1.0f);
        pcm.push_back(SDL_Swap16LE(static_cast<std::int16_t>(std::lround(v * 32767.0f))));
    }
    const auto count = static_cast<std::int64_t>(pcm.size());
    const auto estimate = (input_end - delay) / 3 - count;
    auto start = estimate;
    if (previous_end_) start = std::llabs(estimate - *previous_end_) <= kRate / 32 ? *previous_end_ : std::max(*previous_end_, estimate);
    for (auto i = std::max<std::int64_t>(0, -start); i < count;) {
        const auto pos = start + i;
        auto p = page(pos / SpeechPage::length);
        if (writing_ != p) {
            if (writing_) writing_->close_writer();
            writing_ = p;
        }
        const auto n = std::min(count - i, p->start + SpeechPage::length - pos);
        if (p->write(pos, std::span<const std::int16_t>(pcm).subspan(i, n))) spoken_ += n;
        i += n;
    }
    previous_end_ = start + count;
    end_ = std::max(end_, start + count);
}

bool SpeechTrack::write_wav(const std::string& path, std::string* error) const {
    const auto count = end_ + kRate / 2;
    if (count > (UINT32_MAX - 36) / 2) {
        if (error) *error = std::make_error_code(std::errc::file_too_large).message();
        return false;
    }
    SDL_IOStream* out = SDL_IOFromFile(path.c_str(), "wb");
    if (!out) { if (error) *error = SDL_GetError(); return false; }
    const auto header = wav_header(count, kRate);
    bool ok = SDL_WriteIO(out, header.data(), header.size()) == header.size();
    std::vector<std::int16_t> pcm(SpeechPage::length);
    for (std::int64_t pos = 0; ok && pos < count; pos += SpeechPage::length) {
        const auto n = static_cast<std::size_t>(std::min(SpeechPage::length, count - pos));
        std::fill_n(pcm.begin(), n, 0);
        const auto p = pages_.find(pos / SpeechPage::length);
        ok = (p == pages_.end() || p->second->read(pos, std::span(pcm).first(n))) && SDL_WriteIO(out, pcm.data(), 2 * n) == 2 * n;
    }
    if (!SDL_CloseIO(out)) ok = false;
    if (!ok && error) *error = SDL_GetError();
    return ok;
}

}  // namespace nbtvgui
