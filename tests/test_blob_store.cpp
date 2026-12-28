// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/blob_store.h"
#include "common/elf_info.h"
#include "common/path_util.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iterator>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
namespace fs = std::filesystem;
using BbCache::BlobType;

int main() {
    const auto parent=fs::current_path()/"test-output";
    fs::create_directories(parent);
    auto pattern=(parent/"blob-store-XXXXXX").string();
    assert(mkdtemp(pattern.data()));
    const fs::path root=pattern;
    assert(setenv("BB_GPU_USER_DIR",pattern.c_str(),1)==0);
    Common::FS::SetUserPath(Common::FS::PathType::CacheDir,root);
    Common::ElfInfo::Instance().Set("TEST", "", 0, 0);
    auto& store=BbCache::BlobStore::Instance();
    assert(!store.Flush());
    store.Open();
    assert(store.Flush());
    // A child opening the cache after Flush must see the complete profile,
    // including repeated writes to the same name in FIFO order.
    for (unsigned i=0;i<128;++i)
        assert(store.Save(BlobType::ShaderProfile,"profile",std::vector<u8>(4096,u8(i))));
    assert(store.Flush());
    {
        std::ifstream file(store.Directory()/"profile.bin",std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(file)),{});
        assert(bytes==std::vector<u8>(4096,127));
    }
    const auto published_profile=store.Directory()/"profile.bin";
    const pid_t child=fork();
    assert(child>=0);
    if (child==0) {
        // Use only async-signal-safe calls after forking the writer process.
        const int fd=open(published_profile.c_str(),O_RDONLY);
        std::array<u8,4096> bytes{};
        const auto n=fd<0 ? -1 : read(fd,bytes.data(),bytes.size());
        bool valid=n==ssize_t(bytes.size());
        for (auto value:bytes) valid=valid && value==127;
        if (fd>=0) close(fd);
        _exit(valid ? 0 : 1);
    }
    int status=0;
    assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);

    // A FIFO holds a real write after the worker has removed it from the
    // queue. An empty queue alone must not release a flush barrier.
    const auto pipe=store.Directory()/"held.bin.tmp";
    assert(mkfifo(pipe.c_str(),0600)==0);
    const int reader=open(pipe.c_str(),O_RDONLY|O_NONBLOCK);
    assert(reader>=0);
    const int pipe_capacity=fcntl(reader,F_GETPIPE_SZ);
    assert(pipe_capacity>0);
    const auto size=std::size_t(pipe_capacity)*4;
    assert(store.Save(BlobType::ShaderProfile,"held",std::vector<u8>(size,0x5a)));
    pollfd ready{reader,POLLIN,0};
    assert(poll(&ready,1,5000)==1 && (ready.revents&POLLIN));
    auto barrier=std::async(std::launch::async,[&] { return store.Flush(); });
    auto second_barrier=std::async(std::launch::async,[&] { return store.Flush(); });
    assert(barrier.wait_for(100ms)==std::future_status::timeout);
    assert(second_barrier.wait_for(100ms)==std::future_status::timeout);
    std::array<u8,4096> buffer;
    std::size_t received=0;
    while (received<size) {
        ready.revents=0;
        assert(poll(&ready,1,5000)==1 && (ready.revents&POLLIN));
        const auto bytes=read(reader,buffer.data(),buffer.size());
        assert(bytes>0);
        for (ssize_t i=0;i<bytes;++i) assert(buffer[i]==0x5a);
        received+=std::size_t(bytes);
    }
    assert(barrier.wait_for(5s)==std::future_status::ready && barrier.get());
    assert(second_barrier.wait_for(5s)==std::future_status::ready && second_barrier.get());
    assert(close(reader)==0);
    assert(fs::exists(store.Directory()/"held.bin"));

    // An unwritable replacement cannot be published as a successful flush,
    // and the previous profile remains intact.
    fs::create_directory(store.Directory()/"profile.bin.tmp");
    assert(store.Save(BlobType::ShaderProfile,"profile",std::vector<u8>{1,2,3}));
    assert(!store.Flush());
    {
        std::ifstream file(store.Directory()/"profile.bin",std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(file)),{});
        assert(bytes==std::vector<u8>(4096,127));
    }
    store.Close();
    assert(!store.Flush());
    store.Open();
    assert(store.Save(BlobType::ShaderProfile,"after",std::vector<u8>{4,5,6}));
    assert(store.Flush()); // a new session has no stale failure state
    // Close must still drain writes without a preceding Flush.
    assert(store.Save(BlobType::ShaderProfile,"last",std::vector<u8>{7,8,9}));
    const auto last=store.Directory()/"last.bin";
    store.Close();
    std::ifstream file(last,std::ios::binary);
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(file)),{});
    assert((bytes==std::vector<u8>{7,8,9}));
    file.close();
    {
        BbCache::BlobStore scoped;
        scoped.Open();
        assert(scoped.Save(BlobType::ShaderProfile,"destructor",std::vector<u8>{10,11,12}));
    } // destruction must wake/drain/join a worker even without explicit Close
    std::ifstream final_file(last.parent_path()/"destructor.bin",std::ios::binary);
    const std::vector<u8> final_bytes((std::istreambuf_iterator<char>(final_file)),{});
    assert((final_bytes==std::vector<u8>{10,11,12}));
    final_file.close();

    // Parallel startup ReadAhead serves cached blobs from RAM across multiple queries (as
    // WarmUp calls ForEachBlob(ShaderMeta) twice) until FinishPreload() releases the memory.
    {
        BbCache::BlobStore cached;
        cached.Open();
        assert(cached.Save(BlobType::ShaderMeta,"0xdeadbeef_0",std::vector<u8>{1,2,3,4}));
        assert(cached.Save(BlobType::ShaderBinary,"0xdeadbeef_0",std::vector<u32>{0x07230203u,5u}));
        assert(cached.Save(BlobType::PipelineKey,"pipe_1",std::vector<u8>{9,8,7}));
        assert(cached.Flush());
        cached.Close();

        cached.Open();
        unsetenv("BB_CACHE_READ_AHEAD");
        cached.ReadAhead();
        // Replace on-disk files with empty files while preloaded: ReadAhead memory must satisfy Load & ForEachBlob.
        const auto meta_file=cached.Directory()/"0xdeadbeef_0.meta";
        const auto key_file=cached.Directory()/"pipe_1.key";
        assert(fs::remove(meta_file));
        assert(fs::remove(key_file));
        std::vector<u8> meta_out;
        cached.Load(BlobType::ShaderMeta,"0xdeadbeef_0",meta_out);
        assert((meta_out==std::vector<u8>{1,2,3,4}));
        std::vector<u32> spv_out;
        cached.Load(BlobType::ShaderBinary,"0xdeadbeef_0",spv_out);
        assert((spv_out==std::vector<u32>{0x07230203u,5u}));
        int key_hits=0;
        cached.ForEachBlob(BlobType::PipelineKey,[&](std::vector<u8>&& data) {
            assert((data==std::vector<u8>{9,8,7}));
            ++key_hits;
        });
        cached.ForEachBlob(BlobType::PipelineKey,[&](std::vector<u8>&& data) {
            assert((data==std::vector<u8>{9,8,7}));
            ++key_hits;
        });
        assert(key_hits==2);
        cached.FinishPreload();
        meta_out.clear();
        cached.Load(BlobType::ShaderMeta,"0xdeadbeef_0",meta_out);
        assert(meta_out.empty()); // released after FinishPreload
        cached.Close();
    }

    // ForEachBlob streams one blob at a time without holding ahead_mutex across callbacks:
    // reentrant Load(), Save(), and FinishPreload() stay deadlock-free, 0-byte blobs are
    // preserved, and non-preloaded types (.in) still fall back to disk while ahead is active.
    {
        BbCache::BlobStore stream;
        stream.Open();
        assert(stream.Save(BlobType::ShaderMeta, "empty_meta", std::vector<u8>{}));
        assert(stream.Save(BlobType::ShaderMeta, "meta_a", std::vector<u8>{11, 22}));
        assert(stream.Save(BlobType::ShaderMeta, "meta_b", std::vector<u8>{33, 44}));
        assert(stream.Save(BlobType::ShaderBinary, "meta_a", std::vector<u32>{0x07230203u}));
        assert(stream.Save(BlobType::ShaderInput, "input_only", std::vector<u8>{7, 8, 9}));
        assert(stream.Flush());
        stream.Close();

        stream.Open();
        unsetenv("BB_CACHE_READ_AHEAD");
        stream.ReadAhead();

        // Non-preloaded .in files are served from disk even while ahead holds .meta/.spv blobs.
        int input_hits = 0;
        stream.ForEachBlob(BlobType::ShaderInput, [&](std::vector<u8>&& data) {
            assert((data == std::vector<u8>{7, 8, 9}));
            ++input_hits;
        });
        assert(input_hits == 1);

        // Reentrant Load() + Save() inside ForEachBlob callback: must see empty_meta and never deadlock.
        int meta_hits = 0;
        int empty_hits = 0;
        stream.ForEachBlob(BlobType::ShaderMeta, [&](std::vector<u8>&& data) {
            ++meta_hits;
            if (data.empty()) {
                ++empty_hits;
            }
            std::vector<u32> spv;
            stream.Load(BlobType::ShaderBinary, "meta_a", spv);
            assert((spv == std::vector<u32>{0x07230203u}));
            assert(stream.Save(BlobType::ShaderProfile, "reentrant", std::vector<u8>{1}));
        });
        assert(meta_hits == 3 && empty_hits == 1);
        assert(stream.Flush());

        // Reentrant FinishPreload() during ForEachBlob stops safely without UB or deadlock.
        int stopped_hits = 0;
        stream.ForEachBlob(BlobType::ShaderMeta, [&](std::vector<u8>&&) {
            ++stopped_hits;
            stream.FinishPreload();
        });
        assert(stopped_hits == 1);
        stream.Close();
    }

    // Open() removes orphaned regular .tmp files from interrupted runs without touching directories
    // or valid cache entries; multi-threaded ReadAhead handles >64 blobs cleanly.
    {
        BbCache::BlobStore cleanup;
        cleanup.Open();
        const auto orphan_file = cleanup.Directory() / "interrupted.spv.tmp";
        const auto keep_dir = cleanup.Directory() / "keep_dir.tmp";
        const auto bogus_meta_dir = cleanup.Directory() / "bogus.meta";
        {
            std::ofstream out(orphan_file, std::ios::binary);
            out << "partial";
        }
        fs::create_directory(keep_dir);
        fs::create_directory(bogus_meta_dir);
        for (int i = 0; i < 80; ++i) {
            assert(cleanup.Save(BlobType::ShaderMeta, "many_" + std::to_string(i),
                                std::vector<u8>{u8(i), u8(i ^ 0x55)}));
        }
        assert(cleanup.FlushFor(std::chrono::milliseconds(5000)));
        cleanup.Close();
        assert(!cleanup.FlushFor(std::chrono::milliseconds(50)));

        assert(fs::exists(orphan_file));
        cleanup.Open();
        assert(!fs::exists(orphan_file));
        assert(fs::is_directory(keep_dir));
        assert(fs::is_directory(bogus_meta_dir));
        cleanup.ReadAhead();
        int read_ahead_metas = 0;
        cleanup.ForEachBlob(BlobType::ShaderMeta, [&](std::vector<u8>&&) { ++read_ahead_metas; });
        assert(read_ahead_metas == 83); // 3 from stream + 80 from cleanup; bogus.meta dir ignored
        for (int i = 0; i < 80; ++i) {
            std::vector<u8> out;
            cleanup.Load(BlobType::ShaderMeta, "many_" + std::to_string(i), out);
            assert((out == std::vector<u8>{u8(i), u8(i ^ 0x55)}));
        }
        cleanup.FinishPreload();
        int disk_metas = 0;
        cleanup.ForEachBlob(BlobType::ShaderMeta, [&](std::vector<u8>&&) { ++disk_metas; });
        assert(disk_metas == 83);
        cleanup.Close();
    }
    fs::remove_all(root);
}
