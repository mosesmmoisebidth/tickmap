// Streams a raw or gzip-compressed (single or multi-member) file in chunks, on a reader
// thread, so decompression overlaps parsing.
#pragma once
#include <zlib.h>

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define TICKMAP_FSEEK _fseeki64
#define TICKMAP_FTELL _ftelli64
#else
#define TICKMAP_FSEEK fseeko
#define TICKMAP_FTELL ftello
#endif

namespace tickmap {

class ChunkReader {
 public:
  ChunkReader(const std::string& path, size_t chunk = 4 << 20) : chunk_(chunk) {
    f_ = std::fopen(path.c_str(), "rb");
    if (!f_) { error_ = "cannot open " + path; done_ = true; return; }
    uint8_t magic[2] = {0, 0};
    gzip_ = std::fread(magic, 1, 2, f_) == 2 && magic[0] == 0x1f && magic[1] == 0x8b;
    TICKMAP_FSEEK(f_, 0, SEEK_END);
    file_size_ = uint64_t(TICKMAP_FTELL(f_));
    TICKMAP_FSEEK(f_, 0, SEEK_SET);
    thread_ = std::thread([this] { run(); });
  }
  ~ChunkReader() {
    { std::lock_guard<std::mutex> g(mu_); stop_ = true; }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (f_) std::fclose(f_);
  }

  // Next decompressed chunk; empty when the file is finished.
  std::vector<uint8_t> next() {
    std::unique_lock<std::mutex> g(mu_);
    cv_.wait(g, [&] { return !queue_.empty() || done_; });
    if (queue_.empty()) return {};
    std::vector<uint8_t> c = std::move(queue_.front());
    queue_.pop_front();
    cv_.notify_all();
    return c;
  }

  bool gzip() const { return gzip_; }
  uint64_t file_size() const { return file_size_; }
  uint64_t compressed_read() const { return compressed_read_; }
  const std::string& error() const { return error_; }
  double inflate_seconds() const { return inflate_seconds_; }

 private:
  void push(std::vector<uint8_t>&& c) {
    std::unique_lock<std::mutex> g(mu_);
    cv_.wait(g, [&] { return queue_.size() < 8 || stop_; });
    queue_.push_back(std::move(c));
    cv_.notify_all();
  }
  void finish() {
    std::lock_guard<std::mutex> g(mu_);
    done_ = true;
    cv_.notify_all();
  }
  void run() {
    std::vector<uint8_t> in(1 << 20);
    if (!gzip_) {
      for (;;) {
        std::vector<uint8_t> out(chunk_);
        const size_t n = std::fread(out.data(), 1, out.size(), f_);
        if (n == 0 || stop_) break;
        compressed_read_ += n;
        out.resize(n);
        push(std::move(out));
      }
      finish();
      return;
    }
    z_stream z{};
    inflateInit2(&z, 16 + MAX_WBITS);
    std::vector<uint8_t> out(chunk_);
    z.next_out = out.data();
    z.avail_out = uInt(out.size());
    bool eof = false;
    while (!stop_) {
      if (z.avail_in == 0 && !eof) {
        const size_t n = std::fread(in.data(), 1, in.size(), f_);
        compressed_read_ += n;
        if (n == 0) eof = true;
        z.next_in = in.data();
        z.avail_in = uInt(n);
      }
      if (z.avail_in == 0 && eof) break;
      const int r = inflate(&z, Z_NO_FLUSH);
      if (r == Z_STREAM_END) {
        inflateReset(&z);  // concatenated gzip members
      } else if (r != Z_OK && r != Z_BUF_ERROR) {
        error_ = std::string("inflate error: ") + (z.msg ? z.msg : "?");
        break;
      }
      if (z.avail_out == 0) {
        push(std::move(out));
        out = std::vector<uint8_t>(chunk_);
        z.next_out = out.data();
        z.avail_out = uInt(out.size());
      }
    }
    out.resize(out.size() - z.avail_out);
    if (!out.empty()) push(std::move(out));
    inflateEnd(&z);
    finish();
  }

  std::FILE* f_ = nullptr;
  size_t chunk_;
  bool gzip_ = false;
  uint64_t file_size_ = 0;
  volatile uint64_t compressed_read_ = 0;
  double inflate_seconds_ = 0;
  std::string error_;
  std::thread thread_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> queue_;
  bool done_ = false, stop_ = false;
};

}  // namespace tickmap
