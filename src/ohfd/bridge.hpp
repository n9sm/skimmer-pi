#pragma once

// Optional OHFD side-channel for skimmer-soapy.
// Consumes the existing CF32 stream; it never opens or retunes the SDR.
// The OHFD decoder receives 800 Hz complex baseband on stdin.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>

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
      const double sinc = (k == 0) ? 2.0 * fc :
          std::sin(2.0 * M_PI * fc * k) / (M_PI * k);
      const double w = 0.42 - 0.5 * std::cos(2.0 * M_PI * i / (taps - 1)) +
                       0.08 * std::cos(4.0 * M_PI * i / (taps - 1));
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
  Frontend() : stage1_(24, 192000.0, 1450.0, 513),
               stage2_(10, 8000.0, 260.0, 201) {}

  std::vector<float> process(const float *iq, size_t frames) {
    std::vector<float> out;
    out.reserve((frames / 240 + 2) * 2);
    constexpr double two_pi = 6.2831853071795864769;
    constexpr double offset = 2600.0;
    const double step = -two_pi * offset / 192000.0;
    for (size_t i = 0; i < frames; ++i) {
      const double c = std::cos(phase_);
      const double s = std::sin(phase_);
      const float re = static_cast<float>(iq[2 * i] * c - iq[2 * i + 1] * s);
      const float im = static_cast<float>(iq[2 * i] * s + iq[2 * i + 1] * c);
      phase_ += step;
      if (phase_ < -two_pi || phase_ > two_pi) phase_ = std::remainder(phase_, two_pi);
      float r1 = 0.0f, i1 = 0.0f;
      if (!stage1_.push(re, im, r1, i1)) continue;
      float r2 = 0.0f, i2 = 0.0f;
      if (stage2_.push(r1, i1, r2, i2)) {
        out.push_back(r2);
        out.push_back(i2);
      }
    }
    return out;
  }

 private:
  FirDecimator stage1_, stage2_;
  double phase_ = 0.0;
};

class Bridge {
 public:
  Bridge(std::string binary, std::string callsign, std::string grid,
         bool directory)
      : binary_(std::move(binary)), callsign_(std::move(callsign)),
        grid_(std::move(grid)), directory_(directory) {}

  ~Bridge() { stop(); }
  Bridge(const Bridge &) = delete;
  Bridge &operator=(const Bridge &) = delete;

  void start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (thread_.joinable()) return;
    stopping_ = false;
    thread_ = std::thread(&Bridge::worker, this);
  }

  void feed(const float *iq, size_t frames, double dial_hz) {
    Block b;
    b.dial_hz = dial_hz;
    b.iq.assign(iq, iq + frames * 2);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_) return;
      if (queue_.size() >= 32) {
        queue_.clear();
        gap_ = true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
      }
      queue_.push_back(std::move(b));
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
    stop_decoder();
  }

  uint64_t dropped_blocks() const {
    return dropped_.load(std::memory_order_relaxed);
  }

 private:
  struct Block { std::vector<float> iq; double dial_hz = 0.0; };

  static std::string frequency_arg(double hz) {
    std::ostringstream s;
    s.setf(std::ios::fixed);
    s.precision(0);
    s << hz;
    return s.str();
  }

  bool start_decoder(double dial_hz) {
    int p[2];
    if (::pipe(p) != 0) {
      std::cerr << "[OHFD] pipe failed: " << std::strerror(errno) << "\n";
      return false;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(p[0]); ::close(p[1]);
      std::cerr << "[OHFD] fork failed: " << std::strerror(errno) << "\n";
      return false;
    }
    if (pid == 0) {
      ::dup2(p[0], STDIN_FILENO);
      ::close(p[0]); ::close(p[1]);
      std::vector<std::string> args{
        binary_, "--rate", "800", "--format", "cf32",
        "--dial", frequency_arg(dial_hz), "--rx-call", callsign_
      };
      if (!grid_.empty()) {
        args.push_back("--rx-grid");
        args.push_back(grid_);
      }
      if (directory_) {
        args.push_back("--directory-url");
        args.push_back("https://ohfd.org");
      }
      std::vector<char *> argv;
      for (auto &a : args) argv.push_back(a.data());
      argv.push_back(nullptr);
      ::execvp(argv[0], argv.data());
      std::fprintf(stderr, "[OHFD] cannot execute %s: %s\n",
                   binary_.c_str(), std::strerror(errno));
      _exit(127);
    }
    ::close(p[0]);
    decoder_fd_ = p[1];
    decoder_pid_ = pid;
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
        const pid_t r = ::waitpid(decoder_pid_, &status, WNOHANG);
        if (r == decoder_pid_ || (r < 0 && errno == ECHILD)) {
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
    Frontend frontend;
    double active_dial = 0.0;
    while (true) {
      Block block;
      bool restart = false;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || gap_ || !queue_.empty(); });
        if (stopping_) break;
        if (gap_) {
          gap_ = false;
          queue_.clear();
          restart = true;
        } else if (!queue_.empty()) {
          block = std::move(queue_.front());
          queue_.pop_front();
        }
      }
      if (restart) {
        stop_decoder();
        frontend = Frontend();
        active_dial = 0.0;
        continue;
      }
      if (block.iq.empty()) continue;
      if (std::fabs(block.dial_hz - active_dial) > 0.5) {
        stop_decoder();
        frontend = Frontend();
        active_dial = block.dial_hz;
        if (!start_decoder(active_dial)) continue;
      }
      auto baseband = frontend.process(block.iq.data(), block.iq.size() / 2);
      if (decoder_fd_ >= 0 && !baseband.empty()) {
        const char *ptr = reinterpret_cast<const char *>(baseband.data());
        size_t left = baseband.size() * sizeof(float);
        while (left) {
          const ssize_t n = ::write(decoder_fd_, ptr, left);
          if (n > 0) { ptr += n; left -= static_cast<size_t>(n); }
          else if (n < 0 && errno == EINTR) continue;
          else {
            stop_decoder();
            active_dial = 0.0;
            break;
          }
        }
      }
    }
    stop_decoder();
  }

  std::string binary_, callsign_, grid_;
  bool directory_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Block> queue_;
  bool stopping_ = false;
  bool gap_ = false;
  std::thread thread_;
  int decoder_fd_ = -1;
  pid_t decoder_pid_ = -1;
  std::atomic<uint64_t> dropped_{0};
};

}  // namespace skim_ohfd
