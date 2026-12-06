// MIT License. Copyright (c) 2026 João Alano and GT4Recomp contributors.
//
// CORE2 GPU recording on a thread of its own (GT4_CORE2_THREADED=1; off by default).
//
// The renderer calls the same methods it calls on Gpu. With the switch off every call goes straight to Gpu, as before. With it
// on, calls that only record GPU work (draws, image creation, uploads, decodes, patches, the display merge) are queued, with
// copies of everything they point to, and a worker thread runs them on Gpu in the same order; the GS thread goes on with the next
// batch meanwhile. Calls that hand a result back (readbacks, the GPU CLUT, the images the presenter reads) first wait until the
// worker has run everything queued before them, then run on the calling thread while the worker is idle. Gpu itself is not
// thread-safe; only one thread touches it at any time.
//
// Image ids: Gpu numbers a new image with the last freed id, else the next new one; the queue keeps the same bookkeeping, so it
// hands the caller the id Gpu will give, and the worker checks it.
#pragma once

#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core2_gpu.hpp"
#include "core2_tuning.hpp"

namespace hwgs::core2 {

class GpuQueue {
public:
    GpuQueue() = default;
    ~GpuQueue() { Stop(); }
    GpuQueue(const GpuQueue &) = delete;
    GpuQueue &operator=(const GpuQueue &) = delete;

    // ---- set-up and fixed facts (no queue) ----
    bool Init(const gpu::VulkanHandles &handles, std::uint32_t scale, float shift, std::string &error) {
        if (!gpu_.Init(handles, scale, shift, error)) return false;
        const char *v = std::getenv("GT4_CORE2_THREADED");
        if (v != nullptr && std::strcmp(v, "0") != 0) SetThreaded(true);
        return true;
    }
    // Once per VBlank: follows tuning::gpu_thread (the F2 menu) when it is set.
    void FollowTuning() {
        const int wanted = tuning::gpu_thread.load(std::memory_order_relaxed);
        if (wanted != tuning::kUnset && (wanted != 0) != threaded_) SetThreaded(wanted != 0);
    }
    // Starts or stops queueing. Stopping waits for the worker (Gpu is then the GS thread's alone); starting takes Gpu's image
    // table so the ids handed out next match.
    void SetThreaded(bool on) {
        if (on == threaded_) return;
        if (!on) {
            std::string error;
            Wait(error);
            threaded_ = false;
            std::fprintf(stderr, "[core2] GPU recording back on the GS thread\n");
            return;
        }
        gpu_.ImageTable(alive_, freeIds_);
        if (!worker_.joinable()) worker_ = std::thread([this] { Run(); });
        threaded_ = true;
        std::fprintf(stderr, "[core2] GPU recording on its own thread (GT4_CORE2_THREADED=1 or the F2 menu)\n");
    }
    bool Ready() const { return gpu_.Ready(); }
    bool Integrated() const { return gpu_.Integrated(); }
    std::uint32_t Scale() const { return gpu_.Scale(); }
    std::uint32_t MaxNativeSide() const { return gpu_.MaxNativeSide(); }
    bool Threaded() const { return threaded_; }
    void MarkFrame() {
        if (!threaded_) return gpu_.MarkFrame();
        Post([this](std::string &) {
            gpu_.MarkFrame();
            return true;
        });
    }

    bool PrepareShaders(const Gpu::ShaderProgress &progress, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.PrepareShaders(progress, error);
    }
    // PC VR live render resolution: after everything queued, with the worker idle (Scale and MaxNativeSide read Gpu directly).
    bool Rescale(std::uint32_t scale, float shift, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.Rescale(scale, shift, error);
    }

    // ---- images ----
    ImageId CreateImage(std::uint32_t nativeWidth, std::uint32_t nativeHeight, bool scaled, std::string &error) {
        if (!threaded_) return gpu_.CreateImage(nativeWidth, nativeHeight, scaled, error);
        if (!Healthy(error)) return kNoImage;
        ImageId id;
        if (!freeIds_.empty()) {
            id = freeIds_.back();
            freeIds_.pop_back();
            alive_[static_cast<std::size_t>(id)] = true;
        } else {
            id = static_cast<ImageId>(alive_.size());
            alive_.push_back(true);
        }
        Post([this, id, nativeWidth, nativeHeight, scaled](std::string &e) {
            const ImageId got = gpu_.CreateImage(nativeWidth, nativeHeight, scaled, e);
            if (got == id) return true;
            if (e.empty()) e = "CORE2 threaded: image id " + std::to_string(got) + " where " + std::to_string(id) + " was handed out";
            return false;
        });
        return id;
    }
    bool GrowImage(ImageId id, std::uint32_t nativeWidth, std::uint32_t nativeHeight, std::string &error) {
        if (!threaded_) return gpu_.GrowImage(id, nativeWidth, nativeHeight, error);
        return Post([=, this](std::string &e) { return gpu_.GrowImage(id, nativeWidth, nativeHeight, e); }, error);
    }
    void DestroyImage(ImageId id) {
        if (!threaded_) return gpu_.DestroyImage(id);
        if (id < 0 || static_cast<std::size_t>(id) >= alive_.size() || !alive_[static_cast<std::size_t>(id)]) return;
        alive_[static_cast<std::size_t>(id)] = false;
        freeIds_.push_back(id);
        Post([this, id](std::string &) {
            gpu_.DestroyImage(id);
            return true;
        });
    }
    bool CopyImage(ImageId from, ImageId to, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1, std::string &error) {
        if (!threaded_) return gpu_.CopyImage(from, to, x0, y0, x1, y1, error);
        return Post([=, this](std::string &e) { return gpu_.CopyImage(from, to, x0, y0, x1, y1, e); }, error);
    }
    bool ClearImage(ImageId id, std::uint32_t word, std::string &error) {
        if (!threaded_) return gpu_.ClearImage(id, word, error);
        return Post([=, this](std::string &e) { return gpu_.ClearImage(id, word, e); }, error);
    }
    bool UploadImage(ImageId id, std::uint32_t width, std::uint32_t height, const std::uint32_t *texels, std::string &error) {
        if (!threaded_) return gpu_.UploadImage(id, width, height, texels, error);
        auto copy = std::make_shared<std::vector<std::uint32_t>>(texels, texels + static_cast<std::size_t>(width) * height);
        return Post([=, this](std::string &e) { return gpu_.UploadImage(id, width, height, copy->data(), e); }, error);
    }

    // ---- draws ----
    bool Draw(const DrawBatch &batch, std::string &error) {
        if (!threaded_) return gpu_.Draw(batch, error);
        struct Payload {
            DrawBatch batch;
            std::vector<gpu::GpuVertex> vertices;
            std::vector<gpu::GpuDraw> draws;
        };
        auto p = std::make_shared<Payload>();
        p->batch = batch;
        if (batch.vertices) p->vertices = *batch.vertices;
        if (batch.draws) p->draws = *batch.draws;
        p->batch.vertices = batch.vertices ? &p->vertices : nullptr;
        p->batch.draws = batch.draws ? &p->draws : nullptr;
        return Post([this, p](std::string &e) { return gpu_.Draw(p->batch, e); }, error);
    }

    // ---- GS memory on the GPU, textures, CLUT ----
    bool UploadGlm(const std::uint8_t *memory, const std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges, std::string &error) {
        if (!threaded_) return gpu_.UploadGlm(memory, ranges, error);
        // The ranges' bytes as they are now (the GS thread goes on changing GS memory), put back at their offsets on the worker.
        auto bytes = std::make_shared<std::vector<std::uint8_t>>();
        for (const auto &[offset, size] : ranges) bytes->insert(bytes->end(), memory + offset, memory + offset + size);
        auto list = std::make_shared<std::vector<std::pair<std::uint32_t, std::uint32_t>>>(ranges);
        return Post([this, bytes, list](std::string &e) {
            std::size_t at = 0;
            for (const auto &[offset, size] : *list) {
                std::memcpy(Scratch() + offset, bytes->data() + at, size);
                at += size;
            }
            return gpu_.UploadGlm(Scratch(), *list, e);
        }, error);
    }
    void SetDecodeWindow(const std::uint8_t *memory, std::uint32_t firstPage, std::uint32_t pageCount) {
        if (!threaded_) return gpu_.SetDecodeWindow(memory, firstPage, pageCount);
        constexpr std::uint32_t kPageBytes = 8192, kPages = 512;
        auto pages = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(pageCount) * kPageBytes);
        for (std::uint32_t i = 0; i < pageCount; ++i) {
            const std::uint32_t page = (firstPage + i) % kPages;
            std::memcpy(pages->data() + static_cast<std::size_t>(i) * kPageBytes, memory + static_cast<std::size_t>(page) * kPageBytes, kPageBytes);
        }
        Post([this, pages, firstPage, pageCount](std::string &) {
            for (std::uint32_t i = 0; i < pageCount; ++i) {
                const std::uint32_t page = (firstPage + i) % kPages;
                std::memcpy(Scratch() + static_cast<std::size_t>(page) * kPageBytes, pages->data() + static_cast<std::size_t>(i) * kPageBytes, kPageBytes);
            }
            gpu_.SetDecodeWindow(Scratch(), firstPage, pageCount);
            return true;
        });
    }
    bool DecodeTexture(ImageId id, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t width, std::uint32_t height,
                       const std::uint32_t *palette, std::string &error, std::uint32_t originX = 0, std::uint32_t originY = 0) {
        if (!threaded_) return gpu_.DecodeTexture(id, bp, bw, psm, width, height, palette, error, originX, originY);
        std::shared_ptr<std::vector<std::uint32_t>> pal;
        if (palette) pal = std::make_shared<std::vector<std::uint32_t>>(palette, palette + 256);
        return Post([=, this](std::string &e) {
            return gpu_.DecodeTexture(id, bp, bw, psm, width, height, pal ? pal->data() : nullptr, e, originX, originY);
        }, error);
    }
    bool DecodeTextureGpuClut(ImageId id, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t width, std::uint32_t height,
                              const GpuPalette &palette, std::string &error, std::uint32_t originX = 0, std::uint32_t originY = 0) {
        if (!threaded_) return gpu_.DecodeTextureGpuClut(id, bp, bw, psm, width, height, palette, error, originX, originY);
        return Post([=, this](std::string &e) { return gpu_.DecodeTextureGpuClut(id, bp, bw, psm, width, height, palette, e, originX, originY); }, error);
    }
    bool GenerateMipLevel(ImageId id, std::uint32_t srcX, std::uint32_t srcY, std::uint32_t srcW, std::uint32_t srcH, std::uint32_t dstX,
                          std::uint32_t dstY, std::uint32_t dstW, std::uint32_t dstH, std::string &error) {
        if (!threaded_) return gpu_.GenerateMipLevel(id, srcX, srcY, srcW, srcH, dstX, dstY, dstW, dstH, error);
        return Post([=, this](std::string &e) { return gpu_.GenerateMipLevel(id, srcX, srcY, srcW, srcH, dstX, dstY, dstW, dstH, e); }, error);
    }
    bool ClutFromTarget(ImageId target, const ClutTargetLoad &load, std::string &error) {
        if (!threaded_) return gpu_.ClutFromTarget(target, load, error);
        return Post([=, this](std::string &e) { return gpu_.ClutFromTarget(target, load, e); }, error);
    }
    bool PaletteRowFromGpuClut(ImageId palettes, std::uint32_t row, std::uint32_t psm, const GpuPalette &palette, std::string &error) {
        if (!threaded_) return gpu_.PaletteRowFromGpuClut(palettes, row, psm, palette, error);
        return Post([=, this](std::string &e) { return gpu_.PaletteRowFromGpuClut(palettes, row, psm, palette, e); }, error);
    }
    bool WriteClut(std::uint32_t first, std::uint32_t count, const std::uint16_t *halfwords, std::string &error) {
        if (!threaded_) return gpu_.WriteClut(first, count, halfwords, error);
        // Gpu::WriteClut reads entries [first, first + count) of `halfwords`.
        auto copy = std::make_shared<std::vector<std::uint16_t>>(halfwords, halfwords + first + count);
        return Post([=, this](std::string &e) { return gpu_.WriteClut(first, count, copy->data(), e); }, error);
    }
    bool ReadClut(std::uint16_t halfwords[512], std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ReadClut(halfwords, error);
    }
    bool MaterializeTarget(ImageId id, std::uint32_t psm, std::uint32_t tbp, std::uint32_t tbw, std::int32_t x0, std::int32_t y0, std::int32_t x1,
                           std::int32_t y1, bool fullWord, std::string &error) {
        if (!threaded_) return gpu_.MaterializeTarget(id, psm, tbp, tbw, x0, y0, x1, y1, fullWord, error);
        return Post([=, this](std::string &e) { return gpu_.MaterializeTarget(id, psm, tbp, tbw, x0, y0, x1, y1, fullWord, e); }, error);
    }
    bool Patch(ImageId id, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1, const std::vector<std::uint32_t> &words,
               std::uint32_t mask, std::string &error) {
        if (!threaded_) return gpu_.Patch(id, x0, y0, x1, y1, words, mask, error);
        auto copy = std::make_shared<std::vector<std::uint32_t>>(words);
        return Post([=, this](std::string &e) { return gpu_.Patch(id, x0, y0, x1, y1, *copy, mask, e); }, error);
    }
    bool PatchFromGlm(ImageId id, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::int32_t x0, std::int32_t y0, std::int32_t x1,
                      std::int32_t y1, std::uint32_t mask, std::string &error) {
        if (!threaded_) return gpu_.PatchFromGlm(id, bp, bw, psm, x0, y0, x1, y1, mask, error);
        return Post([=, this](std::string &e) { return gpu_.PatchFromGlm(id, bp, bw, psm, x0, y0, x1, y1, mask, e); }, error);
    }

    // ---- results (wait for the worker first) ----
    bool Reduce(ImageId id, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1, std::vector<std::uint32_t> &words, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.Reduce(id, x0, y0, x1, y1, words, error);
    }
    bool ReduceMany(const std::vector<Gpu::ReduceRequest> &requests, std::vector<std::vector<std::uint32_t>> &words, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ReduceMany(requests, words, error);
    }
    bool ReduceLater(ImageId id, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1, std::uint32_t &ticket, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ReduceLater(id, x0, y0, x1, y1, ticket, error);
    }
    bool TakeReduced(std::uint32_t ticket, std::vector<std::uint32_t> &words, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.TakeReduced(ticket, words, error);
    }
    bool ReadImage(ImageId id, std::uint32_t width, std::uint32_t height, std::vector<std::uint32_t> &words, std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ReadImage(id, width, height, words, error);
    }
    bool ReadDisplay(std::uint32_t width, std::uint32_t height, std::vector<std::uint32_t> &pixels, std::string &error, bool presentScaled,
                     bool fxaa = false) {
        if (!Wait(error)) return false;
        return gpu_.ReadDisplay(width, height, pixels, error, presentScaled, fxaa);
    }
    bool Submit(bool wait, std::string &error) {
        if (!threaded_) return gpu_.Submit(wait, error);
        if (!wait) return Post([this](std::string &e) { return gpu_.Submit(false, e); }, error);
        if (!Wait(error)) return false;
        return gpu_.Submit(true, error);
    }

    // ---- the frame's display (queued), and the images the presenter reads (wait) ----
    bool Tone(ImageId id, std::uint32_t nativeWidth, std::uint32_t nativeHeight, const std::uint32_t palette[256], std::string &error) {
        if (!threaded_) return gpu_.Tone(id, nativeWidth, nativeHeight, palette, error);
        auto copy = std::make_shared<std::vector<std::uint32_t>>(palette, palette + 256);
        return Post([=, this](std::string &e) { return gpu_.Tone(id, nativeWidth, nativeHeight, copy->data(), e); }, error);
    }
    bool Compose(const std::uint32_t words[28], ImageId sourceA, ImageId sourceB, std::uint32_t outWidth, std::uint32_t outHeight, std::string &error) {
        if (!threaded_) return gpu_.Compose(words, sourceA, sourceB, outWidth, outHeight, error);
        std::array<std::uint32_t, 28> copy{};
        std::memcpy(copy.data(), words, sizeof(std::uint32_t) * 28);
        return Post([=, this](std::string &e) { return gpu_.Compose(copy.data(), sourceA, sourceB, outWidth, outHeight, e); }, error);
    }
    bool Deinterlace(const gpu::GpuDrawer::DeinterlaceStep &step, std::string &error) {
        if (!threaded_) return gpu_.Deinterlace(step, error);
        return Post([=, this](std::string &e) { return gpu_.Deinterlace(step, e); }, error);
    }
    bool Fxaa(std::uint32_t width, std::uint32_t height, std::string &error) {
        if (!threaded_) return gpu_.Fxaa(width, height, error);
        return Post([=, this](std::string &e) { return gpu_.Fxaa(width, height, e); }, error);
    }
    bool PresentScale(bool fromFxaa, std::uint32_t width, std::uint32_t height, std::uint32_t outWidth, std::uint32_t outHeight, float sharpness,
                      std::string &error) {
        if (!threaded_) return gpu_.PresentScale(fromFxaa, width, height, outWidth, outHeight, sharpness, error);
        return Post([=, this](std::string &e) { return gpu_.PresentScale(fromFxaa, width, height, outWidth, outHeight, sharpness, e); }, error);
    }
    std::uint64_t DisplayImage() {
        std::string error;
        Wait(error);
        return gpu_.DisplayImage();
    }
    std::uint64_t PresentImage() {
        std::string error;
        Wait(error);
        return gpu_.PresentImage();
    }
    std::uint64_t FxaaImage() {
        std::string error;
        Wait(error);
        return gpu_.FxaaImage();
    }
    std::uint64_t TargetImage(ImageId id) const {  // const: the renderer reads the VR eye images from const helpers
        std::string error;
        Wait(error);
        return gpu_.TargetImage(id);
    }

    // ---- diagnostics ----
    bool ProfileStart(std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ProfileStart(error);
    }
    bool ProfileReport(std::string &error) {
        if (!Wait(error)) return false;
        return gpu_.ProfileReport(error);
    }
    // Exact counters: threaded, after the worker ran everything queued.
    const Core2GpuStats &Stats() const {
        std::string error;
        Wait(error);
        return gpu_.Stats();
    }
    // Without a wait: threaded, the worker's counters as of its last finished call (a per-VBlank sampler reads these, so it
    // never holds the GS thread back).
    const Core2GpuStats &StatsSnapshot() const {
        if (!threaded_) return gpu_.Stats();
        std::lock_guard<std::mutex> lock(statsMutex_);
        statsView_ = statsCopy_;
        return statsView_;
    }
    std::string BarrierReport() {
        std::string error;
        Wait(error);
        return gpu_.BarrierReport();
    }

private:
    using Task = std::function<bool(std::string &)>;

    // Queues a call; a failure of an earlier queued call is reported now (the renderer stops on it, as on a direct failure).
    bool Post(Task task, std::string &error) {
        if (!Healthy(error)) return false;
        Post(std::move(task));
        return true;
    }
    void Post(Task task) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify_one();
    }
    bool Healthy(std::string &error) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_.empty()) return true;
        error = failure_;
        return false;
    }
    // Waits until the worker ran everything queued (then Gpu is the caller's until the next Post). False on a queued failure.
    bool Wait(std::string &error) const {
        if (!threaded_) return true;
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, [this] { return tasks_.empty() && !busy_; });
        if (failure_.empty()) return true;
        error = failure_;
        return false;
    }
    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            wake_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
            if (tasks_.empty() && stop_) return;
            Task task = std::move(tasks_.front());
            tasks_.pop_front();
            busy_ = true;
            const bool failed = !failure_.empty();
            lock.unlock();
            std::string error;
            const bool ok = failed || task(error);  // after a failure the rest is dropped (the renderer stops anyway)
            {
                std::lock_guard<std::mutex> statsLock(statsMutex_);
                statsCopy_ = gpu_.Stats();
            }
            lock.lock();
            if (!ok && failure_.empty()) failure_ = error.empty() ? std::string("CORE2 threaded GPU call failed") : error;
            busy_ = false;
            if (tasks_.empty()) idle_.notify_all();
        }
    }
    void Stop() {
        if (!worker_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        worker_.join();
    }
    // A worker-side copy of GS memory (4 MiB): queued GLM uploads and decode windows put their bytes back here at their offsets.
    std::uint8_t *Scratch() {
        if (scratch_.empty()) scratch_.resize(4u * 1024u * 1024u);
        return scratch_.data();
    }

    // Mutable: a const query still waits for the worker, and Gpu is then the caller's.
    mutable Gpu gpu_;
    bool threaded_ = false;
    std::thread worker_;
    mutable std::mutex mutex_;
    mutable std::condition_variable wake_, idle_;
    std::deque<Task> tasks_;
    bool busy_ = false, stop_ = false;
    std::string failure_;
    std::vector<bool> alive_;
    std::vector<ImageId> freeIds_;
    std::vector<std::uint8_t> scratch_;
    mutable std::mutex statsMutex_;
    Core2GpuStats statsCopy_;
    mutable Core2GpuStats statsView_;
};

}  // namespace hwgs::core2
