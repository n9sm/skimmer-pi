#pragma once

// Optional OHFD side-channel for skimmer-soapy.
// It consumes the existing SoapySDR CF32 stream and never opens or retunes the SDR.
// Output to ohfd-decode is interleaved little-endian CF32 at 800 complex samples/s.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace skim_ohfd {

class FirDecimator {
 public:
  FirDecimator(unsigned factor, double fs, double cutoff, unsigned taps)
      : factor_(factor), coeff_(taps), delay_(taps), pos_(0), phase_(0) {
    const double fc = cutoff / fs;
    const int mid = static_cast<int>(taps / 2);
    double sum = 0.0;
    for (unsigned i = 0; i < taps; ++i) {
      const int k = static_cast<int>(i) - mid;
      constexpr double pi = 3.14159265358979323846;
      const double sinc = (k == 0) ? 2.0 * fc :
          std::sin(2.0 * pi * fc * k) / (pi * k);
      const double w = 0.42 - 0.5 * std::cos(2.0 * pi * i / (taps - 1)) +
                       0.08 * std::cos(4.0 * pi * i / (taps - 1));
      coeff_[i] = static_cast<float>(sinc * w);
      sum += coeff_[i];
    }
    for (float &v : coeff_) v = static_cast<float>(v / sum);
  }

  bool push(float re, float im, float &out_re, float &out_im) {
    delay_[pos_] = {re, im};
    pos_ = (pos_ + 1) % delay_.size();
    phase_ = (phase_ + 1) % factor_;
    if (phase_ != 0) return false;

    double rr = 0.0, ii = 0.0;
    size_t p = pos_;
    for (size_t i = 0; i < coeff_.size(); ++i) {
      p = (p == 0) ? delay_.size() - 1 : p - 1;
      rr += coeff_[i] * delay_[p].first;
      ii += coeff_[i] * delay_[p].second;
    }
    out_re = static_cast<float>(rr);
    out_im = static_cast<float>(ii);
    return true;
  }

 private:
  unsigned factor_;
  std::vector<float> coeff_;
  std::vector<std::pair<float, float>> delay_;
  size_t pos_;
  unsigned phase_;
};

class Frontend {
 public:
  explicit Frontend(double input_rate, double offset_hz)
      : input_rate_(input_rate), offset_hz_(offset_hz),
        stage1_(static_cast<unsigned>(std::llround(input_rate / 8000.0)),
                input_rate, 1450.0, 513),
        stage2_(10, 8000.0, 260.0, 201) {
    if (std::fabs(input_rate / 8000.0 - std::round(input_rate / 8000.0)) > 1e-6)
      throw std::runtime_error("OHFD frontend requires IQ rate divisible by 8000 Hz");
  }

  std::vector<float> process(const float *iq, size_t frames) {
    std::vector<float> out;
    out.reserve((frames / 240 + 2) * 2);
    constexpr double two_pi = 6.2831853071795864769;
    const double step = -two_pi * offset_hz_ / input_rate_;
    const double step_c = std::cos(step);
    const double step_s = std::sin(step);
    double osc_c = std::cos(phase_);
    double osc_s = std::sin(phase_);

    for (size_t i = 0; i < frames; ++i) {
      const float re = static_cast<float>(iq[2 * i] * osc_c - iq[2 * i + 1] * osc_s);
      const float im = static_cast<float>(iq[2 * i] * osc_s + iq[2 * i + 1] * osc_c);
      const double next_c = osc_c * step_c - osc_s * step_s;
      osc_s = osc_s * step_c + osc_c * step_s;
      osc_c = next_c;
      if ((i & 4095u) == 4095u) {
        const double norm = std::hypot(osc_c, osc_s);
        if (norm > 0.0) { osc_c /= norm; osc_s /= norm; }
      }

      float r1 = 0.0f, i1 = 0.0f;
      if (!stage1_.push(re, im, r1, i1)) continue;
      float r2 = 0.0f, i2 = 0.0f;
      if (stage2_.push(r1, i1, r2, i2)) {
        out.push_back(r2);
        out.push_back(i2);
      }
    }
    phase_ = std::atan2(osc_s, osc_c);
    return out;
  }

 private:
  double input_rate_;
  double offset_hz_;
  FirDecimator stage1_, stage2_;
  double phase_ = 0.0;
};

class Bridge {
 public:
  Bridge(std::string binary, std::string callsign, std::string grid,
         std::string output_path, bool directory, bool pskreporter)
      : binary_(std::move(binary)), callsign_(std::move(callsign)),
        grid_(std::move(grid)), output_path_(std::move(output_path)),
        directory_(directory), pskreporter_(pskreporter) {}

  ~Bridge() { stop(); }
  Bridge(const Bridge &) = delete;
  Bridge &operator=(const Bridge &) = delete;

  void start() {
    // A closed child stdin must not deliver SIGPIPE to the receiver process.
    ::signal(SIGPIPE, SIG_IGN);
    std::lock_guard<std::mutex> lock(mutex_);
    if (thread_.joinable()) return;
    stopping_ = false;
    thread_ = std::thread(&Bridge::worker, this);
  }

  void feed(const float *iq, size_t frames, double dial_hz, double center_hz, double sample_rate) {
    if (!iq || frames == 0) return;
    Block block;
    block.dial_hz = dial_hz;
    block.sample_rate = sample_rate;
    block.center_hz = center_hz;
    block.iq.assign(iq, iq + frames * 2);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      if ((last_dial_hz_ > 0.0 && std::fabs(last_dial_hz_ - dial_hz) > 0.5) ||
          (last_sample_rate_ > 0.0 && std::fabs(last_sample_rate_ - sample_rate) > 0.5)) {
        queue_.clear();
        gap_ = true;
      }
      last_dial_hz_ = dial_hz;
      last_sample_rate_ = sample_rate;
      if (queue_.size() >= 32) {
        queue_.clear();
        gap_ = true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
      }
      queue_.push_back(std::move(block));
    }
    cv_.notify_one();
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!thread_.joinable()) return;
      stopping_ = true;
      queue_.clear();
    }
    cv_.notify_all();
    thread_.join();
  }

  uint64_t dropped_blocks() const {
    return dropped_.load(std::memory_order_relaxed);
  }

 private:
  struct Block {
    std::vector<float> iq;
    double dial_hz = 0.0;
    double sample_rate = 0.0;
    double center_hz = 0.0;
  };

  static std::string frequency_arg(double hz) {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(0);
    out << hz;
    return out.str();
  }

  bool start_decoder(double dial_hz) {
    int pipefd[2];
    if (::pipe(pipefd) != 0) {
      std::cerr << "[OHFD] pipe failed: " << std::strerror(errno) << "\n";
      return false;
    }

    std::vector<std::string> args{
      binary_, "--rate", "800", "--format", "cf32",
      "--dial", frequency_arg(dial_hz), "--rx-call", callsign_
    };
    if (!grid_.empty()) {
      args.push_back("--rx-grid");
      args.push_back(grid_);
    }
    if (pskreporter_) args.push_back("--pskreporter");
    if (directory_) {
      args.push_back("--directory-url");
      args.push_back("https://ohfd.org");
    }

    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
    // Keep the decoder's JSONL output separate from the skimmer console.
    const char *output = output_path_.empty() ? "/dev/null" : output_path_.c_str();
    const int output_flags = output_path_.empty() ? O_WRONLY : (O_WRONLY | O_CREAT | O_APPEND);
    ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output, output_flags, 0644);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    const int rc = ::posix_spawnp(&decoder_pid_, argv[0], &actions, nullptr,
                                  argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[0]);

    if (rc != 0) {
      ::close(pipefd[1]);
      decoder_pid_ = -1;
      std::cerr << "[OHFD] cannot start " << binary_ << ": " << std::strerror(rc) << "\n";
      return false;
    }
    decoder_fd_ = pipefd[1];
    std::cerr << "[OHFD] decoder started at dial " << frequency_arg(dial_hz) << " Hz\n";
    return true;
  }

  void stop_decoder() {
    if (decoder_fd_ >= 0) {
      ::close(decoder_fd_);
      decoder_fd_ = -1;
    }
    if (decoder_pid_ > 0) {
      int status = 0;
      for (int i = 0; i < 20; ++i) {
        const pid_t result = ::waitpid(decoder_pid_, &status, WNOHANG);
        if (result == decoder_pid_ || (result < 0 && errno == ECHILD)) {
          decoder_pid_ = -1;
          return;
        }
        ::usleep(50000);
      }
      ::kill(decoder_pid_, SIGTERM);
      ::waitpid(decoder_pid_, &status, 0);
      decoder_pid_ = -1;
    }
  }

  void worker() {
    std::unique_ptr<Frontend> frontend;
    double active_dial = 0.0;
    double active_rate = 0.0;
    double active_center = 0.0;

    while (true) {
      Block block;
      bool reset = false;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || gap_ || !queue_.empty(); });
        if (stopping_) break;
        if (gap_) {
          gap_ = false;
          queue_.clear();
          reset = true;
        } else if (!queue_.empty()) {
          block = std::move(queue_.front());
          queue_.pop_front();
        }
      }

      if (reset) {
        stop_decoder();
        frontend.reset();
        active_dial = 0.0;
        active_rate = 0.0;
        active_center = 0.0;
        continue;
      }
      if (block.iq.empty()) continue;

      if (std::fabs(block.dial_hz - active_dial) > 0.5 ||
          std::fabs(block.sample_rate - active_rate) > 0.5 ||
          std::fabs(block.center_hz - active_center) > 0.5) {
        stop_decoder();
        try {
          const double offset_hz = block.dial_hz + 2600.0 - block.center_hz;
          if (std::fabs(offset_hz) + 1500.0 >= block.sample_rate / 2.0) {
            std::cerr << "[OHFD] target channel is outside current IQ passband\n";
            active_dial = block.dial_hz;
            active_rate = block.sample_rate;
            active_center = block.center_hz;
            frontend.reset();
            continue;
          }
          frontend.reset(new Frontend(block.sample_rate, offset_hz));
        } catch (const std::exception &e) {
          std::cerr << "[OHFD] frontend: " << e.what() << "\n";
          active_dial = block.dial_hz;
          active_rate = block.sample_rate;
          active_center = block.center_hz;
          frontend.reset();
          continue;
        }
        active_dial = block.dial_hz;
        active_rate = block.sample_rate;
        active_center = block.center_hz;
        if (!start_decoder(active_dial)) {
          // Do not retry/spam on every IQ block; a retune will re-arm startup.
          frontend.reset();
          continue;
        }
      }

      if (!frontend) continue;
      const auto baseband = frontend->process(block.iq.data(), block.iq.size() / 2);
      if (decoder_fd_ >= 0 && !baseband.empty()) {
        const char *ptr = reinterpret_cast<const char *>(baseband.data());
        size_t remaining = baseband.size() * sizeof(float);
        while (remaining > 0) {
          const ssize_t n = ::write(decoder_fd_, ptr, remaining);
          if (n > 0) {
            ptr += n;
            remaining -= static_cast<size_t>(n);
          } else if (n < 0 && errno == EINTR) {
            continue;
          } else {
            stop_decoder();
            frontend.reset();
            active_dial = block.dial_hz;
            active_rate = block.sample_rate;
            active_center = block.center_hz;
            frontend.reset();
            break;
          }
        }
      }
    }
    stop_decoder();
  }

  std::string binary_, callsign_, grid_, output_path_;
  bool directory_;
  bool pskreporter_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Block> queue_;
  bool stopping_ = false;
  bool gap_ = false;
  double last_dial_hz_ = 0.0;
  double last_sample_rate_ = 0.0;
  std::thread thread_;
  int decoder_fd_ = -1;
  pid_t decoder_pid_ = -1;
  std::atomic<uint64_t> dropped_{0};
};

}  // namespace skim_ohfd
