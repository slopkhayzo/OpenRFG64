// Original: volition/vlib/code/cfile/keen_cfile.cpp
//
// cfile's standard file layer over the keen file system (g_pFileSystem). Only CF_IO_MEDIA_HDD is served and files open
// read-only ("Not supported" otherwise).
//
// Notes (decompiled behaviour, kept as is):
// - Files are read sequentially; the position is only set before a read when the file was opened async (m_flags 0x1).
// - keen_cf_open_file does not return its pool entry when the keen open fails.
// - keen_cf_seek with CF_SEEK_END seeks to size - offset; keen_cf_seek_packfile ignores the seek mode (offset from the
//   start of the entry).
// - keen_cf_read_compressed_chain reads the compressed data in blocks (half the data rounded up to 2 KB below 256 KB,
//   128 KB above) into two alternating buffers and inflates the previous block after reading the next one. With an
//   async file the last read is padded to 2 KB.

#include "volition/vlib/code/cfile/keen_cfile.h"
#include "volition/vlib/code/cfile/cfile.h"
#include "volition/vlib/code/cfile/packfile.h"
#include "volition/vlib/code/memory/object_pool.h"
#include "volition/vlib/code/memory/virtual_mempool.h"
#include "volition/vlib/code/memory/vmemory.h"
#include "volition/vlib/code/os/cs_wrapper.h"
#include "volition/vlib/code/util/zlib_vlib.h"
#include "volition/vlib/code/vlib_core/vlib_assert.h"

#include "keen/base/filesystem.hpp"
#include "keen/base/filesystemtypes.hpp"

#include "volition/rfg/code/gamewide/game_trace.h" // DBGSTRD

#include <chrono> // DBGSTRD
#ifdef OPENRFG_X64
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "libdeflate.h"
#include <malloc.h>
#include <condition_variable>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
#endif
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

keen::FileSystem* g_pFileSystem; // 0x01CDBA14

// OpenRFG64 load timing, on stream2's LOADTIME line: the compressed reads split into disk reads and inflating, for
// the libdeflate path (entries of 4 KB and up) and the original zlib path. Counters only.
namespace {
std::atomic<uint64_t> Kcf_fast_calls{0}, Kcf_fast_read_us{0}, Kcf_fast_inflate_us{0}, Kcf_fast_in{0}, Kcf_fast_scatter_us{0},
    Kcf_fast_fallbacks{0}, Kcf_pipe_jobs{0}, Kcf_pipe_wait_us{0};
std::atomic<uint64_t> Kcf_slow_calls{0}, Kcf_slow_read_us{0}, Kcf_slow_inflate_us{0}, Kcf_slow_in{0}, Kcf_slow_out{0};
void kcf_count_slow(long read_us, long inflate_us, unsigned int in, unsigned int out)
{
    ++Kcf_slow_calls;
    Kcf_slow_read_us += (uint64_t)read_us;
    Kcf_slow_inflate_us += (uint64_t)inflate_us;
    Kcf_slow_in += in;
    Kcf_slow_out += out;
}
}  // namespace

void openrfg_cfile_io_reset()
{
    Kcf_fast_calls = 0;
    Kcf_fast_read_us = 0;
    Kcf_fast_inflate_us = 0;
    Kcf_fast_in = 0;
    Kcf_fast_scatter_us = 0;
    Kcf_fast_fallbacks = 0;
    Kcf_pipe_jobs = 0;
    Kcf_pipe_wait_us = 0;
    Kcf_slow_calls = 0;
    Kcf_slow_read_us = 0;
    Kcf_slow_inflate_us = 0;
    Kcf_slow_in = 0;
    Kcf_slow_out = 0;
}

void openrfg_cfile_io_report(char* text, size_t size)
{
    snprintf(text, size, "; of those, libdeflate path %llu entries (%.1f MB in): disk reads %.0f ms, inflating %.0f ms "
                         "(copying to the chain's buffers %.0f ms, %llu redone with zlib; %llu inflated on a worker while the next request "
                         "read, device thread waited %.0f ms for them); "
                         "zlib path %llu entries (%.1f MB in, %.1f MB out): disk reads %.0f ms, inflating %.0f ms",
             (unsigned long long)Kcf_fast_calls.load(), Kcf_fast_in.load() / 1048576.0, Kcf_fast_read_us.load() / 1000.0,
             Kcf_fast_inflate_us.load() / 1000.0, Kcf_fast_scatter_us.load() / 1000.0,
             (unsigned long long)Kcf_fast_fallbacks.load(), (unsigned long long)Kcf_pipe_jobs.load(), Kcf_pipe_wait_us.load() / 1000.0,
             (unsigned long long)Kcf_slow_calls.load(), Kcf_slow_in.load() / 1048576.0,
             Kcf_slow_out.load() / 1048576.0, Kcf_slow_read_us.load() / 1000.0, Kcf_slow_inflate_us.load() / 1000.0);
}

// DBGSTRD: times a call and adds the microseconds to acc.
#define KCF_TIMED(acc, expr)                                                                                          \
    ([&]() {                                                                                                          \
        const auto t0_ = std::chrono::steady_clock::now();                                                            \
        auto r_ = (expr);                                                                                             \
        acc += (long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0_).count(); \
        return r_;                                                                                                    \
    }())

// ---- file-static globals
static object_pool<cf_keen_open_file, 256, 1> Cfile_keen_open_files; // 0x01D3BEE0
static cs_wrapper Cfile_keen_open_files_cs(0); // 0x01D0CB2C
static keen_cf_packfile_handle Cfile_keen_open_packfiles[256]; // 0x01CDA648, cleared by keen_packfile_init
static cs_wrapper Cfile_keen_open_packfiles_cs(0); // 0x01D3E06C

// 0x005649B0 (.h:76)
void cf_keen_open_file::reset()
{
    // m_pFileSystem is left as is.
    m_handle = 0xFFFFFFFF;
    m_flags = 0;
    m_async_num_bytes_to_transfer = 0;
    m_async_num_pad_bytes_to_transfer = 0;
    m_async_num_bytes_read = 0;
    m_async_pad_bytes = 0;
}

// 0x005649D0 (.h:100)
void keen_cf_packfile_handle::reset()
{
    file_handle = nullptr;
    packfile_entry = nullptr;
}

// 0x00565B30 (:73)
void keen_cf_set_filesystem(keen::FileSystem* pFileSystem)
{
    g_pFileSystem = pFileSystem;
}

// 0x00565B40 (:78)
bool keen_cf_getNativeFilePath(char* pBuffer, unsigned int bufferCapacity, const char* pFileName)
{
    return keen::file::getNativeFilePath(pBuffer, bufferCapacity, g_pFileSystem, pFileName);
}

// 0x005B6450 (:92)
static unsigned int keen_cf_read_uncompressed(void* dest_buf, unsigned int num_bytes_to_read, cf_keen_open_file* fp, uint64_t cur_file_pos)
{
    if ((fp->m_flags & 1) != 0)
    {
        keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, cur_file_pos);
    }
    const keen::IoResult<uint32> result = keen::file::read(fp->m_pFileSystem, fp->m_handle, dest_buf, num_bytes_to_read);
    return result.error == keen::IoError_Ok ? result.result : 0;
}

// 0x005982B0 (:109)
bool keen_cf_initialize()
{
    for (int i = 0; i < 256; ++i)
    {
        Cfile_keen_open_files.get_entry(i)->reset();
    }
    return true;
}

// 0x00565B60 (:126)
void keen_cf_abort_async_read(cf_keen_open_file* cfp)
{
    cfp->m_flags |= 8;
}

// 0x00565B70 (:132)
void keen_cf_abort_async_read(keen_cf_packfile_handle* cfp)
{
    cfp->file_handle->m_flags |= 8;
}

// 0x00565B80 (:142)
void keen_cf_reset_async_abort(cf_keen_open_file* cfp)
{
    cfp->m_flags &= ~8u;
}

// 0x00565B90 (:149)
void keen_cf_reset_async_abort(keen_cf_packfile_handle* cfp)
{
    cfp->file_handle->m_flags &= ~8u;
}

#ifdef OPENRFG_X64
// Grow-only cached buffers (per thread, i.e. the stream device thread) so repeated big containers reuse already-faulted-in memory.
struct keen_fast_buf { unsigned char* ptr = nullptr; SIZE_T cap = 0; };
static thread_local keen_fast_buf t_fast_comp;
static thread_local keen_fast_buf t_fast_temp;
static unsigned char* keen_fast_buf_get(keen_fast_buf& b, SIZE_T size)
{
    if (b.cap >= size)
    {
        return b.ptr;
    }
    if (b.ptr != nullptr)
    {
        VirtualFree(b.ptr, 0, MEM_RELEASE);
        b.ptr = nullptr;
        b.cap = 0;
    }
    b.ptr = (unsigned char*)VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (b.ptr != nullptr)
    {
        b.cap = size;
    }
    return b.ptr;
}

// Inflates one buffered entry with libdeflate into dest_buf[0] (direct) or temp, then copies temp out to the chain's
// destinations. comp needs 2 spare bytes after the data. False when libdeflate refuses the stream (or it does not fit).
static bool kcf_inflate(libdeflate_decompressor* ld, unsigned char* comp, unsigned int total_compressed, unsigned char* const* dest_buf, const unsigned int* num_bytes_to_read, unsigned int chain_count, uint64_t out_total, bool direct, unsigned char* temp, size_t& actual_out)
{
    actual_out = 0;
    if (ld == nullptr || (!direct && temp == nullptr))
    {
        return false;
    }
    // The streams end with a sync flush (00 00 FF FF) and no final block or checksum, which libdeflate rejects. After a
    // sync flush the data is byte aligned, so an empty final block (03 00) is appended and the raw deflate data after
    // the 2 byte zlib header is inflated.
    if ((comp[0] & 0x0F) != 8 || (comp[1] & 0x20) != 0)
    {
        return false;
    }
    comp[total_compressed] = 0x03;
    comp[total_compressed + 1] = 0x00;
    unsigned char* out = direct ? dest_buf[0] : temp;
    const size_t out_avail = direct ? (size_t)num_bytes_to_read[0] : (size_t)out_total;
    const int rc_raw = (int)libdeflate_deflate_decompress(ld, comp + 2, (size_t)total_compressed - 2 + 2, out, out_avail, &actual_out);
    if (rc_raw != LIBDEFLATE_SUCCESS)
    {
        if (Game_trace_file != nullptr)
        {
            GAME_TRACE("strf", "libdeflate failed raw_rc=%d in=%u out_expected=%llu hdr=%02x%02x tail=%02x%02x%02x%02x", rc_raw, total_compressed, (unsigned long long)out_total, comp[0], comp[1], comp[total_compressed - 4], comp[total_compressed - 3], comp[total_compressed - 2], comp[total_compressed - 1]);
        }
        return false;
    }
    if (!direct)
    {
        const auto t_scatter = std::chrono::steady_clock::now();
        size_t off = 0;
        for (unsigned int i = 0; i < chain_count && off < actual_out; ++i)
        {
            size_t n = num_bytes_to_read[i];
            if (n > actual_out - off)
            {
                n = actual_out - off;
            }
            if (dest_buf[i] != nullptr)
            {
                memcpy(dest_buf[i], temp + off, n);
            }
            off += n;
        }
        Kcf_fast_scatter_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t_scatter).count();
    }
    return true;
}

// libdeflate refused the stream (or the output did not fit): redo it with zlib from the buffered data. Runs on the
// device thread only (it uses the temp page pool and the shared decompressors).
static unsigned int kcf_zlib_fallback(unsigned char* comp, unsigned int total_compressed, unsigned char** dest_buf, unsigned int* num_bytes_to_read)
{
    ++Kcf_fast_fallbacks;
    zlib_stream* decompressor = cf_alloc_decompressor();
    if (decompressor == nullptr)
    {
        return 0;
    }
    virtual_mempool pool;
    pool.init(Vlib_temp_page_pool, "cf_read_pool", 0xC0000, false, 0x1000);
    unsigned char* inflate_buffer = (unsigned char*)pool.alloc(0x80000, 0);
    unsigned int dest_buf_read_remaining = num_bytes_to_read[0];
    unsigned char* dest_buf_pos = dest_buf[0];
    unsigned int dest_buf_index = 0;
    decompressor->decompress_init();
    const unsigned int total_read = cf_decompress_chain(total_compressed, comp, decompressor, dest_buf, num_bytes_to_read, dest_buf_pos, dest_buf_index, dest_buf_read_remaining, inflate_buffer, 0x80000);
    decompressor->decompress_finish();
    cf_release_decompressor(decompressor);
    return total_read;
}

// Read-while-inflate pipeline for the stream2 device threads (OpenRFG addition, keen_cf_defer_*). Between
// keen_cf_defer_begin and keen_cf_defer_end the fast path below reads an entry and stages its inflate instead of
// running it; stream2 then completes the previous request, starts the staged inflate on this device thread's own
// worker and reads the next request while it runs. One job in flight per device thread. The comp buffers alternate,
// so the next read never touches the in-flight job's input, and the worker only touches the job (never the cfile).
struct kcf_job
{
    unsigned char* comp = nullptr;
    unsigned char* temp = nullptr;
    unsigned int total_compressed = 0;
    uint64_t out_total = 0;
    bool direct = false;
    std::vector<unsigned char*> dest;
    std::vector<unsigned int> sizes;
    bool ok = false;
    size_t actual_out = 0;
};
struct kcf_pipe
{
    keen_fast_buf comp[2];
    int next_comp = 0;
    keen_fast_buf temp;
    libdeflate_decompressor* ld = nullptr;
    bool staged = false;
    bool in_flight = false;
    kcf_job job_staged;
    kcf_job job; // owned by the worker while in_flight
    std::mutex m;
    std::condition_variable cv;
    bool go = false;
    bool done = false;
};
static thread_local bool t_kcf_deferring = false;
static thread_local kcf_pipe* t_kcf_pipe = nullptr;   // created on the first staged entry, kept for the thread's life
static thread_local bool t_kcf_pipe_failed = false;

static void kcf_worker(kcf_pipe* p)
{
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(p->m);
            p->cv.wait(lock, [p] { return p->go; });
            p->go = false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        kcf_job& j = p->job;
        j.ok = kcf_inflate(p->ld, j.comp, j.total_compressed, j.dest.data(), j.sizes.data(), (unsigned int)j.dest.size(), j.out_total, j.direct, j.temp, j.actual_out);
        Kcf_fast_inflate_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        {
            std::lock_guard<std::mutex> lock(p->m);
            p->done = true;
        }
        p->cv.notify_all();
    }
}

// The pipeline of this thread, created on first use; nullptr when it cannot be created (the fast path then inflates
// in place, as without deferring).
static kcf_pipe* kcf_pipe_get()
{
    if (t_kcf_pipe != nullptr || t_kcf_pipe_failed)
    {
        return t_kcf_pipe;
    }
    // Not new (std::nothrow): the game's replacement of it returns null by design (rfg.cpp, "What are you doing here?").
    void* const mem = _aligned_malloc(sizeof(kcf_pipe), alignof(kcf_pipe) > 16 ? alignof(kcf_pipe) : 16);
    kcf_pipe* const p = mem != nullptr ? new (mem) kcf_pipe() : nullptr;
    if (p != nullptr)
    {
        p->ld = libdeflate_alloc_decompressor();
    }
    if (p == nullptr || p->ld == nullptr)
    {
        t_kcf_pipe_failed = true;
        return nullptr;
    }
    try
    {
        std::thread(kcf_worker, p).detach();
    }
    catch (...)
    {
        t_kcf_pipe_failed = true;
        return nullptr; // p is leaked on purpose (once, and only if thread creation fails)
    }
    t_kcf_pipe = p;
    return p;
}

void keen_cf_defer_begin()
{
    t_kcf_deferring = true;
}

bool keen_cf_defer_end()
{
    t_kcf_deferring = false;
    return t_kcf_pipe != nullptr && t_kcf_pipe->staged;
}

void keen_cf_defer_start()
{
    kcf_pipe* const p = t_kcf_pipe;
    if (p == nullptr || !p->staged || p->in_flight)
    {
        return;
    }
    p->staged = false;
    std::swap(p->job, p->job_staged);
    // No job is in flight here, so the temp buffer can grow.
    p->job.temp = p->job.direct ? nullptr : keen_fast_buf_get(p->temp, (SIZE_T)p->job.out_total);
    {
        std::lock_guard<std::mutex> lock(p->m);
        p->done = false;
        p->go = true;
    }
    p->cv.notify_all();
    p->in_flight = true;
    ++Kcf_pipe_jobs;
}

unsigned int keen_cf_defer_finish()
{
    kcf_pipe* const p = t_kcf_pipe;
    if (p == nullptr || !p->in_flight)
    {
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::unique_lock<std::mutex> lock(p->m);
        p->cv.wait(lock, [p] { return p->done; });
    }
    Kcf_pipe_wait_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    p->in_flight = false;
    kcf_job& j = p->job;
    if (j.ok)
    {
        return (unsigned int)j.actual_out;
    }
    return kcf_zlib_fallback(j.comp, j.total_compressed, j.dest.data(), j.sizes.data());
}

// Fast path (OpenRFG addition): reads the whole compressed entry into one buffer and inflates it with libdeflate
// (about 2-3x faster than zlib on streamed containers, which spent most of the load time inflating). Needs the
// number of chain entries so the output size is known; falls back to the zlib path below whenever it cannot be used.
// Returns true when the read was handled (total_read holds the result, 0 on abort), false to use the original path.
// While deferring (see above) it only reads, stages the inflate and returns the expected size.
static bool keen_cf_read_compressed_fast(unsigned char** dest_buf, unsigned int total_compressed, unsigned int* num_bytes_to_read, unsigned int chain_count, cf_keen_open_file* cfp, uint64_t cur_file_pos, unsigned int& total_read_out)
{
    if (chain_count == 0 || total_compressed < 0x1000 || (cfp->m_flags & 8) != 0)
    {
        return false;
    }
    uint64_t out_total = 0;
    for (unsigned int i = 0; i < chain_count; ++i)
    {
        out_total += num_bytes_to_read[i];
    }
    if (out_total == 0 || out_total > 0x60000000ull)
    {
        return false;
    }
    const bool direct = chain_count == 1 && dest_buf[0] != nullptr;
    kcf_pipe* const pipe = t_kcf_deferring ? kcf_pipe_get() : nullptr;
    const bool defer = pipe != nullptr && !pipe->staged;

    const auto t0 = std::chrono::steady_clock::now();
    unsigned char* comp = keen_fast_buf_get(defer ? pipe->comp[pipe->next_comp] : t_fast_comp, (SIZE_T)total_compressed + 0x1000);
    unsigned char* temp = nullptr;
    if (comp != nullptr && !direct && !defer)
    {
        temp = keen_fast_buf_get(t_fast_temp, (SIZE_T)out_total);
    }
    if (comp == nullptr || (!direct && !defer && temp == nullptr))
    {
        return false;
    }

    // Read the compressed data in 1 MB blocks (abort checked between blocks, last read padded for async files).
    bool aborted = false;
    unsigned int done = 0;
    while (done < total_compressed)
    {
        unsigned int size = total_compressed - done;
        if (size > 0x100000)
        {
            size = 0x100000;
        }
        unsigned int read_size = size;
        if (done + size == total_compressed && (cfp->m_flags & 1) != 0)
        {
            const unsigned int pad = (read_size & 0x7FF) == 0 ? 0 : 0x800 - (read_size & 0x7FF);
            read_size += pad;
            cfp->m_async_pad_bytes = pad;
        }
        if ((cfp->m_flags & 8) != 0)
        {
            aborted = true;
            break;
        }
        keen_cf_read_uncompressed(comp + done, read_size, cfp, cur_file_pos);
        if ((cfp->m_flags & 8) != 0)
        {
            aborted = true;
            break;
        }
        cur_file_pos += read_size;
        done += size;
    }
    const auto t1 = std::chrono::steady_clock::now();

    if (defer && !aborted)
    {
        kcf_job& j = pipe->job_staged;
        j.comp = comp;
        j.temp = nullptr;
        j.total_compressed = total_compressed;
        j.out_total = out_total;
        j.direct = direct;
        j.dest.assign(dest_buf, dest_buf + chain_count);
        j.sizes.assign(num_bytes_to_read, num_bytes_to_read + chain_count);
        j.ok = false;
        j.actual_out = 0;
        pipe->staged = true;
        pipe->next_comp ^= 1;
        ++Kcf_fast_calls;
        Kcf_fast_in += total_compressed;
        Kcf_fast_read_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        cfp->m_async_num_bytes_read += (unsigned int)out_total;
        total_read_out = (unsigned int)out_total;
        return true;
    }

    unsigned int total_read = 0;
    const char* path = "libdeflate";
    if (!aborted)
    {
        // One decompressor per thread, kept (it holds no state between calls).
        static thread_local libdeflate_decompressor* t_ld = libdeflate_alloc_decompressor();
        size_t actual_out = 0;
        if (kcf_inflate(t_ld, comp, total_compressed, dest_buf, num_bytes_to_read, chain_count, out_total, direct, temp, actual_out))
        {
            total_read = (unsigned int)actual_out;
        }
        else
        {
            path = "zlib-fallback";
            total_read = kcf_zlib_fallback(comp, total_compressed, dest_buf, num_bytes_to_read);
        }
        cfp->m_async_num_bytes_read += total_read;
    }
    const auto t2 = std::chrono::steady_clock::now();
    ++Kcf_fast_calls;
    Kcf_fast_in += total_compressed;
    Kcf_fast_read_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    Kcf_fast_inflate_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
    if (Game_trace_file != nullptr)
    {
        const long read_ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        const long inflate_ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
        if (read_ms + inflate_ms >= 30)
        {
            GAME_TRACE("strf", "%s compressed=%uKB inflated=%uKB alloc+read=%ldms inflate+scatter=%ldms", path, total_compressed / 1024, total_read / 1024, read_ms, inflate_ms);
        }
    }
    total_read_out = total_read;
    return true;
}
#endif

// 0x005B64A0 (:165)
unsigned int keen_cf_read_compressed_chain(unsigned char** dest_buf, unsigned int total_compressed_bytes_to_read, unsigned int* num_bytes_to_read, cf_keen_open_file* cfp, cf_io_media_types media_type, uint64_t cur_file_pos, unsigned int chain_count)
{
    if (media_type != CF_IO_MEDIA_HDD && media_type != CF_IO_MEDIA_DVD)
    {
        return 0;
    }
#ifdef OPENRFG_X64
    {
        unsigned int fast_result = 0;
        if (keen_cf_read_compressed_fast(dest_buf, total_compressed_bytes_to_read, num_bytes_to_read, chain_count, cfp, cur_file_pos, fast_result))
        {
            return fast_result;
        }
    }
#endif
    long dbg_read_us = 0;
    long dbg_inflate_us = 0;
    virtual_mempool pool;
    pool.init(Vlib_temp_page_pool, "cf_read_pool", 0xC0000, false, 0x1000);
    unsigned char* read_buffers[2];
    read_buffers[0] = (unsigned char*)pool.alloc(0x20000, 0);
    read_buffers[1] = (unsigned char*)pool.alloc(0x20000, 0);
    unsigned char* inflate_buffer = (unsigned char*)pool.alloc(0x80000, 0);

    unsigned int total_read = 0;
    zlib_stream* decompressor = cf_alloc_decompressor();
    if (decompressor == nullptr)
    {
        keen::debug::nativePrintArgs("Unable to allocate a free decompressor, we are attempting to decompress from too many threads at once.");
        return 0;
    }
    unsigned int dest_buf_read_remaining = num_bytes_to_read[0];
    unsigned char* dest_buf_pos = dest_buf[0];
    unsigned int dest_buf_index = 0;
    decompressor->decompress_init();

    if (total_compressed_bytes_to_read < 0x1000)
    {
        KCF_TIMED(dbg_read_us, keen_cf_read_uncompressed(read_buffers[0], total_compressed_bytes_to_read, cfp, cur_file_pos));
        total_read = KCF_TIMED(dbg_inflate_us, cf_decompress_chain(total_compressed_bytes_to_read, read_buffers[0], decompressor, dest_buf, num_bytes_to_read, dest_buf_pos, dest_buf_index, dest_buf_read_remaining, inflate_buffer, 0x80000));
        cfp->m_async_num_bytes_read += total_read;
        decompressor->decompress_finish();
        cf_release_decompressor(decompressor);
        kcf_count_slow(dbg_read_us, dbg_inflate_us, total_compressed_bytes_to_read, total_read);
        return total_read;
    }

    unsigned int block_size;
    if (total_compressed_bytes_to_read < 0x40000)
    {
        block_size = total_compressed_bytes_to_read >> 1;
        if ((block_size & 0x7FF) != 0)
        {
            block_size += 0x800 - (block_size & 0x7FF);
        }
    }
    else
    {
        block_size = 0x20000;
    }

    bool aborted = (cfp->m_flags & 8) != 0;
    if (!aborted)
    {
        unsigned int read_size = block_size <= total_compressed_bytes_to_read ? block_size : total_compressed_bytes_to_read;
        unsigned int last_size = 0xFFFFFFFF;
        KCF_TIMED(dbg_read_us, keen_cf_read_uncompressed(read_buffers[0], read_size, cfp, cur_file_pos));
        aborted = (cfp->m_flags & 8) != 0;
        if (!aborted)
        {
            cur_file_pos += read_size;
            unsigned int remaining = total_compressed_bytes_to_read - read_size;
            int previous = 0;
            int current = 1;
            do
            {
                const unsigned int previous_size = read_size;
                read_size = block_size <= remaining ? block_size : remaining;
                remaining -= read_size;
                if (remaining == 0)
                {
                    last_size = read_size;
                    if ((cfp->m_flags & 1) != 0)
                    {
                        const unsigned int pad = (read_size & 0x7FF) == 0 ? 0 : 0x800 - (read_size & 0x7FF);
                        read_size += pad;
                        cfp->m_async_pad_bytes = pad;
                    }
                }
                if ((cfp->m_flags & 8) != 0)
                {
                    aborted = true;
                    break;
                }
                KCF_TIMED(dbg_read_us, keen_cf_read_uncompressed(read_buffers[current], read_size, cfp, cur_file_pos));
                if ((cfp->m_flags & 8) != 0)
                {
                    aborted = true;
                    break;
                }
                const unsigned int num_inflated = KCF_TIMED(dbg_inflate_us, cf_decompress_chain(previous_size, read_buffers[previous], decompressor, dest_buf, num_bytes_to_read, dest_buf_pos, dest_buf_index, dest_buf_read_remaining, inflate_buffer, 0x80000));
                total_read += num_inflated;
                cfp->m_async_num_bytes_read += num_inflated;
                cur_file_pos += read_size;
                previous = current;
                current = 1 - current;
            }
            while (remaining != 0);
            if (!aborted)
            {
                const unsigned int num_inflated = KCF_TIMED(dbg_inflate_us, cf_decompress_chain(last_size, read_buffers[previous], decompressor, dest_buf, num_bytes_to_read, dest_buf_pos, dest_buf_index, dest_buf_read_remaining, inflate_buffer, 0x80000));
                total_read += num_inflated;
                cfp->m_async_num_bytes_read += num_inflated;
            }
        }
    }
    if (aborted)
    {
        total_read = 0;
    }
    decompressor->decompress_finish();
    cf_release_decompressor(decompressor);
    kcf_count_slow(dbg_read_us, dbg_inflate_us, total_compressed_bytes_to_read, total_read);
    if (Game_trace_file != nullptr && dbg_read_us + dbg_inflate_us >= 30000)
    {
        GAME_TRACE("strd", "compressed=%uKB inflated=%uKB disk_read=%ldms inflate=%ldms", total_compressed_bytes_to_read / 1024, total_read / 1024, dbg_read_us / 1000, dbg_inflate_us / 1000);
    }
    return total_read;
}

// 0x00565BA0 (:359)
unsigned int keen_cf_read_compressed(void* dest_buf, unsigned int total_compressed_bytes_to_read, cf_keen_open_file* cfp, uint64_t cur_file_pos)
{
    exit(1);
}

// 0x00565BB0 (:381)
bool keen_cf_find_file_io_standard(cf_found_info* found_info, const char* filename, cf_io_media_types media_type)
{
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return false;
    }
    keen::FileStatus status;
    if (keen::file::getFileStatusByName(&status, g_pFileSystem, filename, keen::FileStatus::ValueMask_Size | keen::FileStatus::ValueMask_Exists) != keen::IoError_Ok)
    {
        return false;
    }
    strncpy(found_info->m_full_name, filename, cf_found_info::CFFI_FULL_NAME_ARRAY_SIZE);
    found_info->m_size = (unsigned int)status.size;
    found_info->m_full_name[cf_found_info::CFFI_FULL_NAME_ARRAY_SIZE - 1] = '\0';
    found_info->m_searched_system = CF_SEARCH_STANDARD;
    found_info->m_media_type = CF_IO_MEDIA_HDD;
    return true;
}

// 0x005B68A0 (:417)
cf_keen_open_file* keen_cf_open_file(const char* filename, const char* mode, cf_io_media_types media_type, bool async)
{
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return nullptr;
    }
    if (mode[0] != 'r')
    {
        keen::debug::nativePrintArgs("Not supported\n");
        return nullptr;
    }
    Cfile_keen_open_files_cs.enter();
    cf_keen_open_file* fp = Cfile_keen_open_files.alloc(0);
    if (fp == nullptr)
    {
        Cfile_keen_open_files_cs.leave();
        return nullptr;
    }
    fp->reset();
    if (async)
    {
        fp->m_flags = 1;
    }
    const keen::IoResult<uint32> file = keen::file::openFile(g_pFileSystem, filename, keen::FileAccessMode_Read);
    if (file.error != keen::IoError_Ok)
    {
        Cfile_keen_open_files_cs.leave();
        return nullptr;
    }
    fp->m_handle = file.result;
    fp->m_pFileSystem = g_pFileSystem;
    if (mode[0] == 'a')
    {
        // Unreachable: only 'r' gets here.
        const keen::IoResult<uint64> size = keen::file::getFileSize(fp->m_pFileSystem, fp->m_handle);
        keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, size.result);
    }
    Cfile_keen_open_files_cs.leave();
    return fp;
}

// 0x005B69C0 (:504)
keen_cf_packfile_handle* keen_cf_open_packfile_file(const cf_found_info* found_info, const char* mode, bool async)
{
    // Every open entry gets its own keen file on the packfile, positioned at the start of the entry.
    if (found_info->m_media_type > CF_IO_MEDIA_DVD)
    {
        return nullptr;
    }
    Cfile_keen_open_packfiles_cs.enter();
    for (int i = 0; i < 256; ++i)
    {
        keen_cf_packfile_handle* pfp = &Cfile_keen_open_packfiles[i];
        if (pfp->file_handle != nullptr)
        {
            continue;
        }
        v_packfile_entry* entry = found_info->vpe;
        pfp->file_handle = keen_cf_open_file(entry->parent->pathname, mode, CF_IO_MEDIA_HDD, async);
        if (pfp->file_handle == nullptr)
        {
            Cfile_keen_open_packfiles_cs.leave();
            return nullptr;
        }
        pfp->packfile_entry = entry;
        keen::file::setFilePosition(pfp->file_handle->m_pFileSystem, pfp->file_handle->m_handle, (uint64_t)entry->sector * 0x800);
        Cfile_keen_open_packfiles_cs.leave();
        return pfp;
    }
    Cfile_keen_open_packfiles_cs.leave();
    return nullptr;
}

// 0x005C7F20 (:567)
bool keen_cf_close_packfile(keen_cf_packfile_handle* pfp, cf_io_media_types media_type)
{
    if (media_type != CF_IO_MEDIA_HDD && media_type != CF_IO_MEDIA_DVD)
    {
        return false;
    }
    const bool result = keen_cf_close_file(pfp->file_handle, media_type);
    Cfile_keen_open_packfiles_cs.enter();
    pfp->reset();
    Cfile_keen_open_packfiles_cs.leave();
    return result;
}

// 0x005B6A80 (:602)
unsigned int keen_cf_read_packfile(void* dest_buf, keen_cf_packfile_handle* pfp, cf_io_media_types media_type, unsigned int num_bytes_to_read, uint64_t cur_file_pos)
{
    if (media_type != CF_IO_MEDIA_HDD && media_type != CF_IO_MEDIA_DVD)
    {
        return 0;
    }
    v_packfile_entry* entry = pfp->packfile_entry;
    const uint64_t file_pos = cur_file_pos + (uint64_t)entry->sector * 0x800;
    if ((entry->parent->flags & 1) != 0)
    {
        // The whole entry is inflated into dest_buf. The original passes the addresses of dest_buf and of a local as
        // one-entry chains; the chains here get an empty second entry (cf_decompress_chain looks one entry ahead).
        unsigned char* chain_dest_buf[2] = { (unsigned char*)dest_buf, nullptr };
        unsigned int chain_num_bytes[2] = { entry->size, 0 };
        const unsigned int num_read = keen_cf_read_compressed_chain(chain_dest_buf, entry->compressed_size, chain_num_bytes, pfp->file_handle, media_type, file_pos);
        entry->size = chain_num_bytes[0];
        return num_read;
    }
    return keen_cf_read_uncompressed(dest_buf, num_bytes_to_read, pfp->file_handle, file_pos);
}

// 0x005C3500 (:636)
bool keen_cf_close_file(cf_keen_open_file* fp, cf_io_media_types media_type)
{
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return false;
    }
    keen::file::closeFile(fp->m_pFileSystem, fp->m_handle);
    Cfile_keen_open_files_cs.enter();
    Cfile_keen_open_files.free(fp);
    Cfile_keen_open_files_cs.leave();
    return true;
}

// 0x005982F0 (:670)
unsigned int keen_cf_read(void* dest_buf, unsigned int num_bytes_to_read, cf_keen_open_file* fp, cf_io_media_types media_type, uint64_t cur_file_pos, bool abortable)
{
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return 0;
    }
    if ((fp->m_flags & 1) != 0)
    {
        keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, cur_file_pos);
    }
    const keen::IoResult<uint32> result = keen::file::read(fp->m_pFileSystem, fp->m_handle, dest_buf, num_bytes_to_read);
    return result.error == keen::IoError_Ok ? result.result : 0;
}

// 0x00565C60 (:839)
bool keen_cf_seek(cf_keen_open_file* fp, int64_t offset, cf_seek_mode seek_mode, cf_io_media_types media_type)
{
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return false;
    }
    keen::IoError error;
    switch (seek_mode)
    {
    case CF_SEEK_SET:
        error = keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, (uint64_t)offset);
        break;
    case CF_SEEK_CUR:
    {
        const keen::IoResult<uint64> position = keen::file::getFilePosition(fp->m_pFileSystem, fp->m_handle);
        error = keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, position.result + offset);
        break;
    }
    case CF_SEEK_END:
    {
        const keen::IoResult<uint64> size = keen::file::getFileSize(fp->m_pFileSystem, fp->m_handle);
        error = keen::file::setFilePosition(fp->m_pFileSystem, fp->m_handle, size.result - offset);
        break;
    }
    default:
        VLIB_CRITICAL_FAILURE();
        return false;
    }
    return error == keen::IoError_Ok;
}

// 0x00598350 (:876)
bool keen_cf_seek_packfile(keen_cf_packfile_handle* pfp, int offset, cf_seek_mode seek_mode, cf_io_media_types media_type)
{
    if ((pfp->packfile_entry->parent->flags & 1) != 0)
    {
        VLIB_CRITICAL_FAILURE();
    }
    if (media_type != CF_IO_MEDIA_HDD)
    {
        return false;
    }
    const uint64_t position = (uint64_t)pfp->packfile_entry->sector * 0x800 + (int64_t)offset;
    return keen::file::setFilePosition(pfp->file_handle->m_pFileSystem, pfp->file_handle->m_handle, position) == keen::IoError_Ok;
}

// 0x00565D90 (:900)
int keen_cf_sync(cf_keen_open_file*, cf_io_media_types)
{
    return 1;
}

// 0x00565DA0 (:962)
void keen_cf_wait_async(cf_keen_open_file* fp, bool)
{
}

// 0x00565DB0 (:1005)
void keen_packfile_init()
{
    for (int i = 0; i < 256; ++i)
    {
        Cfile_keen_open_packfiles[i].reset();
    }
}
