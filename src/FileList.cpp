// File list. Taken from the FOX library and heavily modified.
// The compare(), compare_nolocale() and compare_locale() functions are adapted from a patch
// submitted by Vladimir Támara Patiño


#include "config.h"
#include "i18n.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <climits>
#include <deque>
#include <fcntl.h>
#include <gio/gio.h>
#include <sys/file.h>
#include <list>
#include <mutex>
#include <vector>
#include <memory>

#include <fx.h>
#include <fxkeys.h>
#include <FXPNGIcon.h>
#include <FXJPGIcon.h>
#include <FXTIFIcon.h>
#if defined(linux)
#include <mntent.h>
#endif

#include "xfedefs.h"
#include "icons.h"
#include "xfeutils.h"
#include "File.h"
#include "FileDict.h"
#include "IconList.h"
#include "MessageBox.h"
#include "InputDialog.h"
#include "StringList.h"
#include "FileList.h"


// Time interval before refreshing the view
#define REFRESH_INTERVAL     1000
#define REFRESH_FREQUENCY    30

// Time interval before opening a folder
#define OPEN_INTERVAL        1000

#define HASH1(x, n)    (((FXuint)(x) * 13) % (n))               // Probe Position [0..n-1]
#define HASH2(x, n)    (1 | (((FXuint)(x) * 17) % ((n) - 1)))   // Probe Distance [1..n-1]


static bool videoThumbnailExtension(const FXString& extension)
{
    return extension == "mp4" || extension == "m4v" || extension == "mkv" ||
           extension == "webm" || extension == "mov" || extension == "avi";
}


// Decode through an owned descriptor. A file replaced by a FIFO must not block
// the thumbnail thread, and the opened file must still match the requested version.
class ThumbnailStream : public FXFileStream
{
public:
    bool openImage(const FXString& path)
    {
        const int fd = ::open(path.text(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
        {
            return false;
        }
        return openDescriptor(fd, FXStreamLoad);
    }

    bool openDescriptor(int fd, FXStreamDirection direction)
    {
        file.attach(fd, direction == FXStreamLoad ? FXIO::Reading : FXIO::Writing);
        return FXStream::open(direction);
    }

    int duplicateDescriptor() const
    {
        return fcntl(file.handle(), F_DUPFD_CLOEXEC, 3);
    }

    bool info(struct stat& value) const
    {
        return fstat(file.handle(), &value) == 0 && S_ISREG(value.st_mode);
    }
};


// Files in this directory contain a versioned identity record followed by PNG pixels.
class ThumbnailDiskCache
{
    static constexpr FXulong byteLimit = THUMBNAIL_CACHE_MAX_BYTES;
    static constexpr size_t entryLimit = THUMBNAIL_CACHE_MAX_ENTRIES;
    static constexpr FXulong pixelLimit = 4 * 1024 * 1024;

    struct Usage
    {
        std::mutex mutex;
        dev_t device = 0;
        ino_t inode = 0;
        FXTime stamp = 0;
        FXulong bytes = 0;
        size_t entries = 0;
        bool known = false;
    };

    struct CacheFile
    {
        FXString name;
        FXulong bytes;
        FXTime lastUsed;
    };

    FXString directory;
    std::shared_ptr<Usage> accounting;

    static bool cacheFileName(const char* name)
    {
        return strlen(name) == 22 && strcmp(name + 16, ".thumb") == 0 &&
               strspn(name, "0123456789abcdef") == 16;
    }

    static FXString cacheName(const FXString& identity)
    {
        // The full identity is also stored in the entry and checked on reads.
        FXulong hash = 14695981039346656037ULL;
        for (FXint i = 0; i < identity.length(); ++i)
        {
            hash = (hash ^ (FXuchar)identity[i]) * 1099511628211ULL;
        }
        FXString name;
        name.format("%016llx.thumb", (unsigned long long)hash);
        return name;
    }

    int openDirectory(bool create) const
    {
        if (directory.empty())
        {
            return -1;
        }

        const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
        int fd = ::open(directory.text(), flags);
        if (fd < 0 && errno == ENOENT && create && xf_mkpath(directory.text(), 0700) == 0)
        {
            fd = ::open(directory.text(), flags);
        }
        struct stat info;
        if (fd >= 0 && (fstat(fd, &info) != 0 || info.st_uid != geteuid() || (info.st_mode & 0022)))
        {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    static bool scanUsage(int fd, Usage& usage, bool evict)
    {
        const int scanFd = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (scanFd < 0)
        {
            return false;
        }
        DIR* stream = fdopendir(scanFd);
        if (!stream)
        {
            ::close(scanFd);
            return false;
        }

        usage.bytes = 0;
        usage.entries = 0;
        std::vector<CacheFile> files;
        for (struct dirent* entry; (entry = readdir(stream)) != NULL; )
        {
            const char* name = entry->d_name;
            if (!cacheFileName(name))
            {
                if (strncmp(name, ".tmp-", 5) == 0 && strlen(name) == 11)
                {
                    // Writers hold the cache lock, so these are abandoned temporary files.
                    unlinkat(fd, name, 0);
                }
                continue;
            }

            struct stat info;
            if (fstatat(fd, name, &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(info.st_mode) &&
                info.st_uid == geteuid())
            {
                usage.bytes += info.st_size;
                ++usage.entries;
                if (evict)
                {
                    files.push_back(CacheFile{name, (FXulong)info.st_size, xf_stat_time(info)});
                }
            }
        }
        closedir(stream);

        if (evict)
        {
            std::sort(files.begin(), files.end(), [](const CacheFile& left, const CacheFile& right) {
                return left.lastUsed < right.lastUsed;
            });
            for (const CacheFile& old : files)
            {
                if (usage.bytes <= byteLimit * 7 / 8 && usage.entries <= entryLimit * 7 / 8)
                {
                    break;
                }
                if (unlinkat(fd, old.name.text(), 0) == 0)
                {
                    usage.bytes -= old.bytes;
                    --usage.entries;
                }
            }
        }

        struct stat info;
        usage.known = fstat(fd, &info) == 0;
        if (usage.known)
        {
            usage.device = info.st_dev;
            usage.inode = info.st_ino;
            usage.stamp = xf_stat_time(info);
        }
        return usage.known;
    }

    static FXuint pngDimension(const FXuchar* bytes)
    {
        return ((FXuint)bytes[0] << 24) | ((FXuint)bytes[1] << 16) | ((FXuint)bytes[2] << 8) | bytes[3];
    }

public:
    ThumbnailDiskCache()
    {
        FXString base = getenv("XDG_CACHE_HOME");
        if (base.empty() || base[0] != PATHSEP)
        {
            const FXString home = FXSystem::getHomeDirectory();
            if (home.empty() || home[0] != PATHSEP)
            {
                return;
            }
            base = home + PATHSEPSTRING ".cache";
        }
        directory = base + PATHSEPSTRING XFECONFIGPATH PATHSEPSTRING "thumbnails";

        // Loader construction takes place on the GUI thread. Workers retain
        // their own references to the accounting for this cache directory.
        static std::map<FXString, std::weak_ptr<Usage>> budgets;
        auto& shared = budgets[directory];
        accounting = shared.lock();
        if (!accounting)
        {
            accounting = std::make_shared<Usage>();
            shared = accounting;
        }
    }

    std::unique_ptr<FXIcon> load(FXApp* app, const FXString& identity, FXint maxSize) const
    {
        const int dir = openDirectory(false);
        if (dir < 0)
        {
            return nullptr;
        }
        const int fd = openat(dir, cacheName(identity).text(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        ::close(dir);
        if (fd < 0)
        {
            return nullptr;
        }

        ThumbnailStream stream;
        struct stat info;
        if (!stream.openDescriptor(fd, FXStreamLoad) || !stream.info(info) || info.st_uid != geteuid() ||
            (FXulong)info.st_size > byteLimit)
        {
            return nullptr;
        }

        std::vector<FXchar> stored(identity.length());
        stream.load(stored.data(), stored.size());
        FXuint transparent = 0;
        FXuint options = 0;
        stream >> transparent >> options;
        const FXlong pngStart = stream.position();
        FXuchar header[24] = {};
        stream.load(header, sizeof(header));
        if (stream.status() != FXStreamOK || memcmp(stored.data(), identity.text(), stored.size()) != 0 ||
            memcmp(header, "\211PNG\r\n\032\n\0\0\0\rIHDR", 16) != 0)
        {
            return nullptr;
        }
        const FXuint width = pngDimension(header + 16);
        const FXuint height = pngDimension(header + 20);
        if (!width || !height || width > (FXuint)maxSize || height > (FXuint)maxSize ||
            (FXulong)width * height > pixelLimit || !stream.position(pngStart))
        {
            return nullptr;
        }

        const FXuint alphaOptions = IMAGE_ALPHACOLOR | IMAGE_ALPHAGUESS | IMAGE_OPAQUE;
        std::unique_ptr<FXIcon> icon(new FXPNGIcon(app, NULL, transparent, options & alphaOptions));
        if (!icon->loadPixels(stream) || !icon->getData())
        {
            return nullptr;
        }

        futimens(fd, NULL);
        return icon;
    }

    void store(const FXString& identity, const FXIcon& icon) const
    {
        if ((FXulong)icon.getWidth() * icon.getHeight() > pixelLimit)
        {
            return;
        }

        FXFile dir;
        const int fd = openDirectory(true);
        if (fd < 0)
        {
            return;
        }
        dir.attach(fd, FXIO::Reading);

        // The file lock coordinates independent Xfe instances. The mutex also
        // protects the directory accounting shared by this process's workers.
        FXFile lock;
        const int lockFd = openat(fd, ".lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (lockFd < 0)
        {
            return;
        }
        lock.attach(lockFd, FXIO::ReadWrite);
        struct stat lockInfo;
        if (fstat(lockFd, &lockInfo) != 0 || !S_ISREG(lockInfo.st_mode) || lockInfo.st_uid != geteuid() ||
            flock(lockFd, LOCK_EX) != 0)
        {
            return;
        }

        Usage& usage = *accounting;
        std::lock_guard<std::mutex> guard(usage.mutex);
        struct stat dirInfo;
        if (fstat(fd, &dirInfo) != 0)
        {
            return;
        }
        if (!usage.known || usage.device != dirInfo.st_dev || usage.inode != dirInfo.st_ino ||
            usage.stamp != xf_stat_time(dirInfo))
        {
            if (!scanUsage(fd, usage, false))
            {
                return;
            }
        }

        const FXString name = cacheName(identity);
        FXString temporary = directory + PATHSEPSTRING ".tmp-XXXXXX";
        const int tempFd = mkstemp(&temporary[0]);
        if (tempFd < 0)
        {
            return;
        }
        fcntl(tempFd, F_SETFD, FD_CLOEXEC);

        ThumbnailStream stream;
        struct stat generated;
        bool written = false;
        if (stream.openDescriptor(tempFd, FXStreamSave))
        {
            stream.save(identity.text(), identity.length());
            stream << (FXuint)icon.getTransparentColor() << icon.getOptions();
            written = fxsavePNG(stream, icon.getData(), icon.getWidth(), icon.getHeight()) &&
                      stream.flush() && stream.status() == FXStreamOK && stream.info(generated);
        }
        stream.close();

        struct stat previous;
        const bool replacing = fstatat(fd, name.text(), &previous, AT_SYMLINK_NOFOLLOW) == 0 &&
                               S_ISREG(previous.st_mode) && previous.st_uid == geteuid();
        if (written && (FXulong)generated.st_size <= byteLimit &&
            renameat(fd, FXPath::name(temporary).text(), fd, name.text()) == 0)
        {
            if (replacing)
            {
                usage.bytes -= FXMIN(usage.bytes, (FXulong)previous.st_size);
            }
            else
            {
                ++usage.entries;
            }
            usage.bytes += generated.st_size;
        }
        else
        {
            ::unlink(temporary.text());
        }

        if (usage.bytes > byteLimit || usage.entries > entryLimit)
        {
            scanUsage(fd, usage, true);
        }
        else if (fstat(fd, &dirInfo) == 0)
        {
            usage.stamp = xf_stat_time(dirInfo);
        }
        else
        {
            usage.known = false;
        }
    }
};


class ThumbnailLoader : public FXThread
{
    static constexpr size_t cacheBudget = 32 * 1024 * 1024;

public:
    struct Key
    {
        dev_t device;
        ino_t inode;
        off_t size;
        FXTime stamp;
        FXint bigSize;
        FXint miniSize;

        bool operator==(const Key& other) const
        {
            return device == other.device && inode == other.inode && size == other.size &&
                   stamp == other.stamp && bigSize == other.bigSize && miniSize == other.miniSize;
        }

        bool matches(const struct stat& info) const
        {
            return S_ISREG(info.st_mode) && device == info.st_dev && inode == info.st_ino &&
                   size == info.st_size && stamp == xf_stat_time(info);
        }
    };

    struct Images
    {
        std::unique_ptr<FXIcon> big;
        std::unique_ptr<FXIcon> mini;

        size_t bytes() const
        {
            return big ? sizeof(FXColor) * ((size_t)big->getWidth() * big->getHeight() +
                                            (size_t)mini->getWidth() * mini->getHeight()) : 0;
        }
    };

    struct Job
    {
        FXString path;
        Key key;
        FXulong version;
    };

    struct Result
    {
        Job job;
        Images images;
    };

    explicit ThumbnailLoader(FXApp* app) : iconSource(app), application(app) {}

    ~ThumbnailLoader() override
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            wake.notify_one();
        }
        if (id())
        {
            join();
        }
    }

    void beginListing()
    {
        batch.clear();
        ++listing;
    }

    FXulong request(const FXString& path, const struct stat& info, FXint bigSize, FXint miniSize)
    {
        const Key key{info.st_dev, info.st_ino, info.st_size, xf_stat_time(info), bigSize, miniSize};
        auto entry = cache.find(path);
        if (entry != cache.end() && !(entry->second.key == key))
        {
            erase(entry);
            entry = cache.end();
        }
        if (entry == cache.end())
        {
            entry = cache.emplace(path, Entry(key, ++version)).first;
        }
        Entry& cached = entry->second;
        if (cached.ready)
        {
            recent.splice(recent.begin(), recent, cached.position);
        }
        else if (cached.listing != listing)
        {
            batch.push_back(Job{path, key, cached.version});
        }
        cached.listing = listing;
        return cached.version;
    }

    const Images* lookup(const FXString& path, FXulong requestedVersion) const
    {
        const auto entry = cache.find(path);
        if (entry != cache.end() && entry->second.ready && entry->second.version == requestedVersion)
        {
            return &entry->second.images;
        }
        return NULL;
    }

    bool submitListing()
    {
        for (auto entry = cache.begin(); entry != cache.end(); )
        {
            if (!entry->second.ready && entry->second.listing != listing)
            {
                entry = cache.erase(entry);
            }
            else
            {
                ++entry;
            }
        }

        std::lock_guard<std::mutex> lock(mutex);
        std::set<FXulong> completed;
        for (const Result& result : results)
        {
            completed.insert(result.job.version);
        }
        queue.clear();
        for (const Job& job : batch)
        {
            if (job.version != decoding && !completed.count(job.version))
            {
                queue.push_back(job);
            }
        }
        batch.clear();
        wake.notify_one();
        return decoding || !queue.empty() || !results.empty();
    }

    bool takeResults(std::deque<Result>& out)
    {
        std::lock_guard<std::mutex> lock(mutex);
        out.swap(results);
        resultBytes = 0;
        wake.notify_one();
        return decoding || !queue.empty();
    }

    void remember(Result&& result)
    {
        auto entry = cache.find(result.job.path);
        if (entry == cache.end() || entry->second.version != result.job.version || entry->second.ready)
        {
            return;
        }
        Entry& cached = entry->second;
        recent.push_front(result.job.path);
        cached.position = recent.begin();
        cached.images = std::move(result.images);
        cached.ready = true;
        cacheBytes += cached.images.bytes();
    }

    void trim()
    {
        while (recent.size() > 4096 || cacheBytes > cacheBudget)
        {
            erase(cache.find(recent.back()));
        }
    }

protected:
    FXint run() override
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            wake.wait(lock, [this] {
                return stopping || (!queue.empty() && results.size() < 32 && resultBytes < cacheBudget);
            });
            if (stopping)
            {
                return 0;
            }
            Job job = std::move(queue.front());
            queue.pop_front();
            decoding = job.version;
            lock.unlock();

            Images images;
            try
            {
                images = decode(job);
            }
            catch (const FXException&)
            {
                // A malformed image keeps the ordinary file icon.
            }

            lock.lock();
            resultBytes += images.bytes();
            results.push_back(Result{std::move(job), std::move(images)});
            decoding = 0;
        }
    }

private:
    struct Entry
    {
        Key key;
        FXulong version;
        FXulong listing = 0;
        bool ready = false;
        Images images;
        std::list<FXString>::iterator position;

        Entry(const Key& value, FXulong number) : key(value), version(number) {}
    };

    void erase(std::map<FXString, Entry>::iterator entry)
    {
        if (entry->second.ready)
        {
            cacheBytes -= entry->second.images.bytes();
            recent.erase(entry->second.position);
        }
        cache.erase(entry);
    }

    static void scaleThumbnail(FXIcon& icon, FXint maximum)
    {
        const FXint width = icon.getWidth();
        const FXint height = icon.getHeight();
        const FXint largest = FXMAX(width, height);
        if (largest > maximum)
        {
            icon.scale(FXMAX(1, (FXlong)maximum * width / largest),
                       FXMAX(1, (FXlong)maximum * height / largest), 1);
        }
    }

    static bool rendererAvailable(const char* executable)
    {
        gchar* path = g_find_program_in_path(executable);
        const bool found = path != NULL;
        g_free(path);
        return found;
    }

    std::unique_ptr<FXIcon> renderPdf(const ThumbnailStream& stream, FXint maximum)
    {
        static const bool haveRenderer = rendererAvailable("pdftoppm");
        if (!haveRenderer)
        {
            return nullptr;
        }

        const FXString size = FXStringVal(FXMIN(maximum, 1024));
        const gchar* args[] = {"pdftoppm", "-f", "1", "-l", "1", "-singlefile", "-scale-to",
                               size.text(), "-png", "-", NULL};
        return renderThumbnail(stream, args);
    }

    std::unique_ptr<FXIcon> renderVideo(const ThumbnailStream& stream, FXint maximum)
    {
        static const bool haveRenderer = rendererAvailable("ffmpegthumbnailer");
        if (!haveRenderer)
        {
            return nullptr;
        }

        // Open the validated file descriptor as a seekable input for frame selection.
        const FXString size = FXStringVal(FXMIN(maximum, 1024));
        const gchar* args[] = {"ffmpegthumbnailer", "-i", "/dev/fd/0", "-o", "-", "-c", "png",
                               "-s", size.text(), NULL};
        return renderThumbnail(stream, args);
    }

    std::unique_ptr<FXIcon> renderThumbnail(const ThumbnailStream& stream, const gchar* const* args)
    {
        const int input = stream.duplicateDescriptor();
        if (input < 0)
        {
            return nullptr;
        }

        const auto flags = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                        G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        GSubprocessLauncher* launcher = g_subprocess_launcher_new(flags);
        g_subprocess_launcher_take_stdin_fd(launcher, input);
        xf_begin_managed_child();
        GSubprocess* renderer = g_subprocess_launcher_spawnv(launcher, args, NULL);
        g_object_unref(launcher);
        if (!renderer)
        {
            xf_end_managed_child();
            return nullptr;
        }

        // Dispatch only this render's I/O and deadline on the thumbnail worker.
        GMainContext* context = g_main_context_new();
        g_main_context_push_thread_default(context);
        struct RenderResult
        {
            GBytes* pixels = NULL;
            bool done = false;
        } result;
        GSource* deadline = g_timeout_source_new(3000);
        g_source_set_callback(deadline, [](gpointer data) -> gboolean {
            g_subprocess_force_exit(G_SUBPROCESS(data));
            return G_SOURCE_REMOVE;
        }, renderer, NULL);
        g_source_attach(deadline, context);
        g_subprocess_communicate_async(renderer, NULL, NULL,
            [](GObject* object, GAsyncResult* completed, gpointer data) {
                auto* result = static_cast<RenderResult*>(data);
                auto* process = G_SUBPROCESS(object);
                const bool ok = g_subprocess_communicate_finish(process, completed, &result->pixels, NULL, NULL);
                if (!ok)
                {
                    g_subprocess_force_exit(process);
                    g_subprocess_wait(process, NULL, NULL);
                }
                if (!ok || !g_subprocess_get_successful(process))
                {
                    g_clear_pointer(&result->pixels, g_bytes_unref);
                }
                result->done = true;
            }, &result);
        while (!result.done)
        {
            g_main_context_iteration(context, TRUE);
        }
        g_source_destroy(deadline);
        g_source_unref(deadline);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        g_object_unref(renderer);
        xf_end_managed_child();

        std::unique_ptr<GBytes, decltype(&g_bytes_unref)> pixels(result.pixels, g_bytes_unref);
        if (!pixels)
        {
            return nullptr;
        }
        gsize length = 0;
        const auto* data = static_cast<const FXuchar*>(g_bytes_get_data(pixels.get(), &length));
        FXMemoryStream png;
        if (!length || !png.open(FXStreamLoad, length, const_cast<FXuchar*>(data)))
        {
            return nullptr;
        }
        std::unique_ptr<FXIcon> icon(new FXPNGIcon(application));
        return icon->loadPixels(png) ? std::move(icon) : nullptr;
    }


    Images decode(const Job& job)
    {
        const Key& key = job.key;
        struct stat info;
        if (::stat(job.path.text(), &info) != 0 || !key.matches(info))
        {
            return Images();
        }

        FXString identity;
        identity.format("XfeThumbnail1\n%llu %llu %lld %lld %d\n",
                        (unsigned long long)key.device, (unsigned long long)key.inode, (long long)key.size,
                        (long long)key.stamp, key.bigSize);
        identity += job.path;

        Images images;
        try
        {
            images.big = diskCache.load(application, identity, key.bigSize);
        }
        catch (const FXException&)
        {
            // Fall back to the source if a cache entry cannot be read.
        }

        if (!images.big)
        {
            ThumbnailStream stream;
            if (!stream.openImage(job.path) || !stream.info(info) || !key.matches(info))
            {
                return Images();
            }

            // FOX decoding and scaling operate on CPU-side pixels. Server resources
            // are allocated only when FileList installs a copy on its GUI thread.
            const FXString extension = FXPath::extension(job.path).lower();
            if (extension == "pdf")
            {
                images.big = renderPdf(stream, key.bigSize);
            }
            else if (videoThumbnailExtension(extension))
            {
                images.big = renderVideo(stream, key.bigSize);
            }
            else
            {
                images.big.reset(iconSource.loadIconStream(stream, extension));
            }
            if (!images.big || !images.big->getData())
            {
                return Images();
            }
            scaleThumbnail(*images.big, key.bigSize);
            if (!stream.info(info) || !key.matches(info) ||
                ::stat(job.path.text(), &info) != 0 || !key.matches(info))
            {
                return Images();
            }

            try
            {
                diskCache.store(identity, *images.big);
            }
            catch (const FXException&)
            {
                // A failed cache write must not discard the in-memory thumbnail.
            }
        }

        if (::stat(job.path.text(), &info) != 0 || !key.matches(info))
        {
            return Images();
        }
        images.mini = cloneIcon(application, *images.big);
        scaleThumbnail(*images.mini, key.miniSize);
        return images;
    }

public:
    static std::unique_ptr<FXIcon> cloneIcon(FXApp* app, const FXIcon& original)
    {
        const FXuint alpha = original.getOptions() & (IMAGE_ALPHACOLOR | IMAGE_ALPHAGUESS | IMAGE_OPAQUE);
        std::unique_ptr<FXIcon> icon(new FXIcon(app, NULL, original.getTransparentColor(), alpha));
        FXColor* pixels;
        const FXint width = original.getWidth();
        const FXint height = original.getHeight();
        if (!FXMEMDUP(&pixels, original.getData(), FXColor, (size_t)width * height))
        {
            throw FXMemoryException(_("Unable to load image"));
        }
        icon->setData(pixels, IMAGE_OWNED | IMAGE_KEEP, width, height);
        return icon;
    }

private:
    ThumbnailDiskCache diskCache;
    FXIconSource iconSource;
    FXApp* application;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> queue;
    std::deque<Result> results;
    size_t resultBytes = 0;
    bool stopping = false;
    FXulong decoding = 0;

    // Cache metadata is used only by the GUI thread.
    std::map<FXString, Entry> cache;
    std::list<FXString> recent;
    size_t cacheBytes = 0;
    FXulong version = 0;
    FXulong listing = 0;
    std::vector<Job> batch;
};


// Keep the worker out of directories, devices, and unsupported file types.
// Owns directory I/O and cached counts. The GUI only submits paths and takes results.
class FolderCounter : public FXThread
{
public:
    using Counts = std::map<FXString, FXlong>;

    ~FolderCounter() override
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            ++generation;
            wake.notify_one();
        }
        if (id())
        {
            join();
        }
    }

    bool submit(const FXString& directory, bool showHidden, std::set<FXString> paths, bool refresh)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (directory != listedDirectory || showHidden != includeHidden || paths.empty())
        {
            ++generation;
            listedDirectory = directory;
            includeHidden = showHidden;
            queue.clear();
            results.clear();
            lastPaths.clear();
        }

        if (refresh || paths != lastPaths)
        {
            lastPaths = paths;
            // Keep pending work in order so repeated refreshes cannot starve the end of the queue.
            for (auto job = queue.begin(); job != queue.end(); )
            {
                if (paths.erase(*job))
                {
                    ++job;
                }
                else
                {
                    job = queue.erase(job);
                }
            }
            if (activeGeneration == generation)
            {
                paths.erase(activePath);
            }
            for (const auto& result : results)
            {
                paths.erase(result.first);
            }
            queue.insert(queue.end(), paths.begin(), paths.end());
            wake.notify_one();
        }
        return !queue.empty() || (activeGeneration == generation && !activePath.empty()) || !results.empty();
    }

    bool takeResults(Counts& out)
    {
        std::lock_guard<std::mutex> lock(mutex);
        out.swap(results);
        return (activeGeneration == generation && !activePath.empty()) || !queue.empty();
    }

protected:
    FXint run() override
    {
        xf_native_stat = true;
        std::unique_lock<std::mutex> lock(mutex);
        while (true)
        {
            wake.wait(lock, [this] { return stopping || !queue.empty(); });
            if (stopping)
            {
                return 0;
            }

            const FXString path = queue.front();
            queue.pop_front();
            const bool showHidden = includeHidden;
            const FXulong version = generation;
            activePath = path;
            activeGeneration = version;
            lock.unlock();

            const FXlong count = countEntries(path, showHidden, version);

            lock.lock();
            activePath.clear();
            if (version == generation && lastPaths.count(path))
            {
                results[path] = count;
            }
        }
    }

private:
    struct Stamp
    {
        dev_t device = 0;
        ino_t inode = 0;
        FXTime time = 0;

        bool operator==(const Stamp& other) const
        {
            return device == other.device && inode == other.inode && time == other.time;
        }
    };

    static Stamp stamp(const struct stat& info)
    {
        return {info.st_dev, info.st_ino, xf_stat_time(info)};
    }

    static bool hiddenStamp(const FXString& path, Stamp& result)
    {
        result = Stamp{};
        if (path.empty())
        {
            return true;
        }
        struct stat info;
        if (stat(path.text(), &info) == 0)
        {
            result = stamp(info);
            return true;
        }
        return errno == ENOENT;
    }

    using CacheKey = std::pair<FXString, bool>;
    struct CachedCount
    {
        Stamp directory;
        Stamp hidden;
        FXlong count;
        std::list<CacheKey>::iterator position;
    };

    FXlong countEntries(const FXString& path, bool showHidden, FXulong version)
    {
        struct stat info;
        if (stat(path.text(), &info) != 0 || !S_ISDIR(info.st_mode) || version != generation)
        {
            return -1;
        }
        const Stamp directory = stamp(info);
        const FXString hiddenPath = showHidden ? FXString::null : FXPath::absolute(path, ".hidden");
        Stamp hidden;
        const bool cacheable = hiddenStamp(hiddenPath, hidden);

        const CacheKey key(path, showHidden);
        const auto cached = cache.find(key);
        if (cacheable && cached != cache.end() && cached->second.directory == directory &&
            cached->second.hidden == hidden)
        {
            recent.splice(recent.begin(), recent, cached->second.position);
            return cached->second.count;
        }
        if (version != generation)
        {
            return -1;
        }

        auto closeDirectory = [](DIR* handle) { closedir(handle); };
        std::unique_ptr<DIR, decltype(closeDirectory)> dir(opendir(path.text()), closeDirectory);
        if (!dir || fstat(dirfd(dir.get()), &info) != 0 || !(stamp(info) == directory))
        {
            return -1;
        }

        std::set<FXString> hiddenNames;
        const FXTime hiddenTime = showHidden ? 0 : xf_read_hidden_names(hiddenPath, hiddenNames);
        FXlong count = 0;
        while (version == generation.load(std::memory_order_relaxed))
        {
            errno = 0;
            const struct dirent* entry = readdir(dir.get());
            if (!entry)
            {
                if (errno)
                {
                    return -1;
                }
                break;
            }
            const char* name = entry->d_name;
            if (name[0] == '.' && (!showHidden || strcmp(name, ".") == 0 || strcmp(name, "..") == 0))
            {
                continue;
            }
            if (hiddenNames.empty() || !hiddenNames.count(name))
            {
                ++count;
            }
        }

        Stamp currentHidden;
        if (version != generation || stat(path.text(), &info) != 0 || !(stamp(info) == directory))
        {
            return -1;
        }
        if (cacheable && hiddenTime == hidden.time && hiddenStamp(hiddenPath, currentHidden) && currentHidden == hidden)
        {
            if (cached != cache.end())
            {
                recent.erase(cached->second.position);
            }
            recent.push_front(key);
            cache[key] = CachedCount{directory, hidden, count, recent.begin()};
            if (cache.size() > 4096)
            {
                cache.erase(recent.back());
                recent.pop_back();
            }
        }
        return count;
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<FXString> queue;
    std::set<FXString> lastPaths;
    Counts results;
    FXString listedDirectory;
    FXString activePath;
    bool stopping = false;
    bool includeHidden = false;
    std::atomic<FXulong> generation{0};
    FXulong activeGeneration = 0;

    // Only the worker accesses the cache and its least-recently-used order.
    std::map<CacheKey, CachedCount> cache;
    std::list<CacheKey> recent;
};


static bool thumbnailExtension(const FXString& path)
{
    static const char* const extensions[] = {
        "bmp", "cur", "gif", "ico", "iff", "jpeg", "jpg", "lbm", "pbm", "pcx", "pdf", "pgm",
        "png", "pnm", "ppm", "ras", "rgb", "tga", "tif", "tiff", "xbm", "xpm"
    };
    const FXString ext = FXPath::extension(path).lower();
    if (videoThumbnailExtension(ext))
    {
        return true;
    }

    for (const char* type : extensions)
    {
        if (ext == type)
        {
            return true;
        }
    }
    return false;
}


// Global variables
extern FXString xdgdatahome;

#if defined(linux)
FXStringDict* fsdevices = NULL; // Devices from fstab
FXStringDict* mtdevices = NULL; // Mounted devices
FXStringDict* updevices = NULL; // Responding devices
#endif


// Initialize static variables
int FileList::name_index = -1;
int FileList::size_index = -1;
int FileList::type_index = -1;
int FileList::ext_index = -1;
int FileList::date_index = -1;
int FileList::user_index = -1;
int FileList::group_index = -1;
int FileList::perms_index = -1;
int FileList::link_index = -1;
int FileList::origpath_index = -1;
int FileList::deldate_index = -1;
int FileList::dirname_index = -1;


// Object implementation
FXIMPLEMENT(FileItem, IconItem, NULL, 0)


// Map
FXDEFMAP(FileList) FileListMap[] =
{
    FXMAPFUNC(SEL_LEFTBUTTONPRESS, 0, FileList::onExpandPress),
    FXMAPFUNC(SEL_LEFTBUTTONRELEASE, 0, FileList::onExpandRelease),
    FXMAPFUNC(SEL_COMMAND, IconList::ID_SHOW_DETAILS, FileList::onCmdView),
    FXMAPFUNC(SEL_COMMAND, IconList::ID_SHOW_BIG_ICONS, FileList::onCmdView),
    FXMAPFUNC(SEL_COMMAND, IconList::ID_SHOW_MINI_ICONS, FileList::onCmdView),
    FXMAPFUNCS(SEL_COMMAND, FileList::ID_ZOOM_OUT, FileList::ID_ZOOM_RESET, FileList::onCmdZoom),
    FXMAPFUNCS(SEL_UPDATE, FileList::ID_ZOOM_OUT, FileList::ID_ZOOM_RESET, FileList::onUpdZoom),
    FXMAPFUNC(SEL_DRAGGED, 0, FileList::onDragged),
    FXMAPFUNC(SEL_TIMEOUT, FileList::ID_REFRESH_TIMER, FileList::onCmdRefreshTimer),
    FXMAPFUNC(SEL_TIMEOUT, FileList::ID_THUMBNAILS_READY, FileList::onThumbnailsReady),
    FXMAPFUNC(SEL_TIMEOUT, FileList::ID_FOLDER_COUNTS_READY, FileList::onFolderCountsReady),
    FXMAPFUNC(SEL_TIMEOUT, FileList::ID_OPEN_TIMER, FileList::onOpenTimer),
    FXMAPFUNC(SEL_DND_ENTER, 0, FileList::onDNDEnter),
    FXMAPFUNC(SEL_DND_LEAVE, 0, FileList::onDNDLeave),
    FXMAPFUNC(SEL_DND_DROP, 0, FileList::onDNDDrop),
    FXMAPFUNC(SEL_DND_MOTION, 0, FileList::onDNDMotion),
    FXMAPFUNC(SEL_DND_REQUEST, 0, FileList::onDNDRequest),
    FXMAPFUNC(SEL_BEGINDRAG, 0, FileList::onBeginDrag),
    FXMAPFUNC(SEL_ENDDRAG, 0, FileList::onEndDrag),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DRAG_COPY, FileList::onCmdDragCopy),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DRAG_MOVE, FileList::onCmdDragMove),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DRAG_LINK, FileList::onCmdDragLink),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DRAG_REJECT, FileList::onCmdDragReject),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DIRECTORY_UP, FileList::onCmdDirectoryUp),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_NAME, FileList::onCmdSortByName),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_DIRNAME, FileList::onCmdSortByDirName),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_TYPE, FileList::onCmdSortByType),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_SIZE, FileList::onCmdSortBySize),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_EXT, FileList::onCmdSortByExt),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_DATE, FileList::onCmdSortByDate),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_USER, FileList::onCmdSortByUser),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_GROUP, FileList::onCmdSortByGroup),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_PERMS, FileList::onCmdSortByPerms),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_LINK, FileList::onCmdSortByLink),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_DELDATE, FileList::onCmdSortByDeldate),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_COL_ORIGPATH, FileList::onCmdSortByOrigpath),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_SORT_REVERSE, FileList::onCmdSortReverse),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_SORT_NATURAL, FileList::onCmdSortNatural),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_SORT_CASE, FileList::onCmdSortCase),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_DIRS_FIRST, FileList::onCmdDirsFirst),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_SET_PATTERN, FileList::onCmdSetPattern),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_SHOW_HIDDEN, FileList::onCmdShowHidden),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_HIDE_HIDDEN, FileList::onCmdHideHidden),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_TOGGLE_HIDDEN, FileList::onCmdToggleHidden),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_TOGGLE_THUMBNAILS, FileList::onCmdToggleThumbnails),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_HEADER_CHANGE, FileList::onCmdHeader),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_REFRESH, FileList::onCmdRefresh),
    FXMAPFUNC(SEL_COMMAND, FileList::ID_CLOSE_FILTER, FileList::onCmdCloseFilter),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_HEADER_CHANGE, FileList::onUpdHeader),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_DIRECTORY_UP, FileList::onUpdDirectoryUp),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_NAME, FileList::onUpdSortByName),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_DIRNAME, FileList::onUpdSortByDirName),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_TYPE, FileList::onUpdSortByType),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_SIZE, FileList::onUpdSortBySize),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_EXT, FileList::onUpdSortByExt),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_DATE, FileList::onUpdSortByDate),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_USER, FileList::onUpdSortByUser),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_GROUP, FileList::onUpdSortByGroup),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_PERMS, FileList::onUpdSortByPerms),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_LINK, FileList::onUpdSortByLink),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_DELDATE, FileList::onUpdSortByDeldate),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_COL_ORIGPATH, FileList::onUpdSortByOrigpath),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_SORT_REVERSE, FileList::onUpdSortReverse),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_SORT_NATURAL, FileList::onUpdSortNatural),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_SORT_CASE, FileList::onUpdSortCase),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_DIRS_FIRST, FileList::onUpdDirsFirst),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_SET_PATTERN, FileList::onUpdSetPattern),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_SHOW_HIDDEN, FileList::onUpdShowHidden),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_HIDE_HIDDEN, FileList::onUpdHideHidden),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_TOGGLE_HIDDEN, FileList::onUpdToggleHidden),
    FXMAPFUNC(SEL_UPDATE, FileList::ID_TOGGLE_THUMBNAILS, FileList::onUpdToggleThumbnails),
    FXMAPFUNC(SEL_UPDATE, 0, FileList::onUpdRefreshTimer),
};


// Object implementation
FXIMPLEMENT(FileList, IconList, FileListMap, ARRAYNUMBER(FileListMap))



// // Construct
FileList::FileList(FXWindow* focuswin, FXComposite* p, FXuint* ic, FXuint nc,
                   FXObject* tgt, FXSelector sel, FXbool showthumbs,
                   FXuint ds, FXuint os, FXuint opts, int x, int y, int w, int h) :
    IconList(p, ic, nc, tgt, sel, opts | ICONLIST_FILELIST, x, y, w, h),
    directory(ROOTDIR), orgdirectory(ROOTDIR), pattern("*")
{
    enableZoom();
    flags |= FLAG_ENABLED | FLAG_DROPTARGET;
    associations = NULL;
    deldate_size = ds;
    origpath_size = os;

    // Columns id
    nbCols = nc;
    for (FXuint i = 0; i < nbCols; i++)
    {
        idCol[i] = ic[i];
    }
    idCol[0] = ID_COL_NAME; // Force first column to name

    // Append headers
    for (FXuint i = 0; i < nbCols; i++)
    {
        appendHeader(getHeaderName(idCol[i]));
    }

    // Not in a search list
    if (!(options & FILELIST_SEARCH))
    {
        // Column ids when in Trash
        idColTrash[0] = ID_COL_NAME; // Force to name
        idColTrash[1] = ID_COL_ORIGPATH;
        idColTrash[2] = ID_COL_DELDATE;
        for (FXuint i = 1; i < nbCols; i++)
        {
            idColTrash[i + 2] = idCol[i];
        }
        nbColsTrash = nbCols + 2;
    }

    // Header indices by name
    name_index = 0; // Always 0
    size_index = getHeaderIndex(ID_COL_SIZE);
    type_index = getHeaderIndex(ID_COL_TYPE);
    ext_index = getHeaderIndex(ID_COL_EXT);
    date_index = getHeaderIndex(ID_COL_DATE);
    user_index = getHeaderIndex(ID_COL_USER);
    group_index = getHeaderIndex(ID_COL_GROUP);
    perms_index = getHeaderIndex(ID_COL_PERMS);
    link_index = getHeaderIndex(ID_COL_LINK);
    origpath_index = getHeaderIndex(ID_COL_ORIGPATH);
    deldate_index = getHeaderIndex(ID_COL_DELDATE);
    dirname_index = getHeaderIndex(ID_COL_DIRNAME);

    // Fractional scaling factor
    FXint res = getApp()->reg().readUnsignedEntry("SETTINGS", "screenres", 100);
    scalefrac = FXMAX(1.0, res / 100.0);

    // Initializations
    matchmode = FILEMATCH_FILE_NAME | FILEMATCH_NOESCAPE;
    associations = new FileDict(getApp());
    dropaction = DRAG_MOVE;
    sortfunc = ascendingCaseNatural;
    dirsfirst = true;
    filter_folders = false;
    allowrefresh = true;
    timestamp = 0;
    counter = 1;
    prevIndex = -1;
    list = NULL;
    displaythumbnails = showthumbs;
    backhist = NULL;
    forwardhist = NULL;
    focuswindow = focuswin;

#if defined(linux)
    // Initialize the fsdevices, mtdevices and updevices lists
    // if it was not done in DirList (useful for XFileWrite, XFilePackage and XFileImage)
    struct mntent* mnt;
    if (fsdevices == NULL)
    {
        // To list file system devices
        fsdevices = new FXStringDict();
        FILE* fstab = setmntent(FSTAB_PATH, "r");
        if (fstab)
        {
            while ((mnt = getmntent(fstab)))
            {
                if (!xf_strequal(mnt->mnt_type, MNTTYPE_IGNORE) && !xf_strequal(mnt->mnt_type, MNTTYPE_SWAP) &&
                    !xf_strequal(mnt->mnt_dir, "/"))
                {
                    if (!strncmp(mnt->mnt_fsname, "/dev/fd", 7))
                    {
                        fsdevices->insert(mnt->mnt_dir, "floppy");
                    }
                    else if (!strncmp(mnt->mnt_type, "iso", 3))
                    {
                        fsdevices->insert(mnt->mnt_dir, "cdrom");
                    }
                    else if (!strncmp(mnt->mnt_fsname, "/dev/zip", 8))
                    {
                        fsdevices->insert(mnt->mnt_dir, "zip");
                    }
                    else if (!strncmp(mnt->mnt_type, "nfs", 3))
                    {
                        fsdevices->insert(mnt->mnt_dir, "nfsdisk");
                    }
                    else if (xf_strequal(mnt->mnt_type, "smbfs") || xf_strequal(mnt->mnt_type, "cifs"))
                    {
                        fsdevices->insert(mnt->mnt_dir, "smbdisk");
                    }
                    else
                    {
                        fsdevices->insert(mnt->mnt_dir, "harddrive");
                    }
                }
            }
            endmntent(fstab);
        }
    }
    if (mtdevices == NULL)
    {
        // To list mounted devices
        mtdevices = new FXStringDict();
        FILE* mtab = setmntent(MTAB_PATH, "r");
        if (mtab)
        {
            while ((mnt = getmntent(mtab)))
            {
                // Filter out some file systems
                FXString mntdir = mnt->mnt_dir;
                if ((mntdir != "/dev/.static/dev") && (mntdir.rfind("gvfs", 4, mntdir.length()) == -1) &&
                    (mntdir.left(4) != "/sys") && (mntdir.left(5) != "/proc"))
                {
                    mtdevices->insert(mnt->mnt_dir, mnt->mnt_type);
                }
            }
            endmntent(mtab);
        }
    }
    if (updevices == NULL)
    {
        // To mark mount points that are up or down
        updevices = new FXStringDict();
        FXString mtstate;
        FILE* mtab = setmntent(MTAB_PATH, "r");

        if (mtab)
        {
            vector_FXString mntlist;
            while ((mnt = getmntent(mtab)))
            {
                // Filter out some file systems
                if (xf_keepmount(mnt->mnt_dir, mnt->mnt_fsname))
                {
                    mntlist.push_back(mnt->mnt_dir);
                }
            }
            endmntent(mtab);

            FXuint timeout = getApp()->reg().readUnsignedEntry("OPTIONS", "mount_timeout", MOUNT_TIMEOUT);

            for (FXuint i = 0; i < mntlist.size(); i++)
            {
                if (xf_statvfs_timeout(mntlist[i].text(), timeout) == 1)
                {
                    mtstate = "down";
                }
                else
                {
                    mtstate = "up";
                }
                updevices->insert(mntlist[i].text(), mtstate.text());
            }
        }
    }
#endif

    // Trashcan location
    trashfileslocation = xdgdatahome + PATHSEPSTRING TRASHFILESPATH;
    trashinfolocation = xdgdatahome + PATHSEPSTRING TRASHINFOPATH;
}


// Get header position from column id
// Return -1 if column id was not found
int FileList::getHeaderIndex(FXuint id)
{
    int index = -1;

    // In a search list
    if (options & FILELIST_SEARCH)
    {
        for (FXuint i = 0; i < nbCols; i++)
        {
            if (idCol[i] == id)
            {
                index = i;
                break;
            }
        }
    }
    // In a normal list
    else
    {
        // In trash
        if (getNumHeaders() == (int)nbColsTrash)
        {
            for (FXuint i = 0; i < nbColsTrash; i++)
            {
                if (idColTrash[i] == id)
                {
                    index = i;
                    break;
                }
            }
        }
        // Not in trash
        else
        {
            for (FXuint i = 0; i < nbCols; i++)
            {
                if (idCol[i] == id)
                {
                    index = i;
                    break;
                }
            }
        }
    }

    return index;
}


#if defined(linux)

// Force mtdevices list refresh
void FileList::refreshMtdevices(void)
{
    struct mntent* mnt;
    FXStringDict* tmpdict = new FXStringDict();
    FILE* mtab = setmntent(MTAB_PATH, "r");

    if (mtab)
    {
        while ((mnt = getmntent(mtab)))
        {
            // Filter out some file systems
            if (xf_keepmount(mnt->mnt_dir, mnt->mnt_fsname))
            {
                tmpdict->insert(mnt->mnt_dir, "");
                if (mtdevices->find(mnt->mnt_dir))
                {
                    mtdevices->remove(mnt->mnt_dir);
                }
                mtdevices->insert(mnt->mnt_dir, mnt->mnt_type);
            }
        }
        endmntent(mtab);
    }

    // Remove mount points that don't exist anymore
    int s;
    for (s = mtdevices->first(); s < mtdevices->size(); s = mtdevices->next(s))
    {
        if (!tmpdict->find(mtdevices->key(s)))
        {
            mtdevices->remove(mtdevices->key(s));
        }
    }

    delete tmpdict;
}

#endif


// Create file list
void FileList::create()
{
    IconList::create();
    if (!deleteType)
    {
        deleteType = getApp()->registerDragType(deleteTypeName);
    }
    if (!urilistType)
    {
        urilistType = getApp()->registerDragType(urilistTypeName);
    }
    getApp()->addTimeout(this, ID_REFRESH_TIMER, REFRESH_INTERVAL);
}


// Cleanup
FileList::~FileList()
{
    getApp()->removeTimeout(this, ID_THUMBNAILS_READY);
    delete thumbnailLoader;
    getApp()->removeTimeout(this, ID_FOLDER_COUNTS_READY);
    delete folderCounter;
    getApp()->removeTimeout(this, ID_REFRESH_TIMER);
    getApp()->removeTimeout(this, ID_OPEN_TIMER);
    delete associations;
    delete forwardhist;
    delete backhist;

    associations = (FileDict*)-1;
    list = (FileItem*)-1L;
}


// Open up folder when hovering long over a folder
long FileList::onOpenTimer(FXObject*, FXSelector, void*)
{
    int xx, yy, index;
    FXuint state;

    getCursorPosition(xx, yy, state);
    index = getItemAt(xx, yy);
    if ((0 <= index) && isItemDirectory(index))
    {
        dropdirectory = getItemPathname(index);
        setDirectory(dropdirectory);
        getApp()->addTimeout(this, ID_OPEN_TIMER, OPEN_INTERVAL);
        prevIndex = -1;
    }
    return 1;
}


// Handle drag-and-drop enter
long FileList::onDNDEnter(FXObject* sender, FXSelector sel, void* ptr)
{
    IconList::onDNDEnter(sender, sel, ptr);

    // Keep original directory
    orgdirectory = getDirectory();

    return 1;
}


// Handle drag-and-drop leave
long FileList::onDNDLeave(FXObject* sender, FXSelector sel, void* ptr)
{
    IconList::onDNDLeave(sender, sel, ptr);

    if (prevIndex != -1)
    {
        setItemMiniIcon(prevIndex, minifoldericon);
        setItemBigIcon(prevIndex, bigfoldericon);
        prevIndex = -1;
    }

    // Cancel open up timer
    getApp()->removeTimeout(this, ID_OPEN_TIMER);

    // Stop scrolling
    stopAutoScroll();

    // Restore original directory
    setDirectory(orgdirectory);
    return 1;
}


// Handle drag-and-drop motion
long FileList::onDNDMotion(FXObject* sender, FXSelector sel, void* ptr)
{
    FXEvent* event = (FXEvent*)ptr;
    int index = -1;

    // Cancel open up timer
    getApp()->removeTimeout(this, ID_OPEN_TIMER);

    // Start autoscrolling
    if (startAutoScroll(event, false))
    {
        return 1;
    }

    // Give base class a shot
    if (IconList::onDNDMotion(sender, sel, ptr))
    {
        return 1;
    }

    // Dropping list of filenames
    if (offeredDNDType(FROM_DRAGNDROP, urilistType))
    {
        index = getItemAt(event->win_x, event->win_y);
        if ((prevIndex != -1) && (prevIndex != index))
        {
            // Symlink folders have a different icon
            if (isItemLink(prevIndex))
            {
                setItemMiniIcon(prevIndex, minifolderlinkicon);
                setItemBigIcon(prevIndex, bigfolderlinkicon);
                deselectItem(prevIndex);
            }
            else
            {
                setItemMiniIcon(prevIndex, minifoldericon);
                setItemBigIcon(prevIndex, bigfoldericon);
                deselectItem(prevIndex);
            }
            prevIndex = -1;
        }

        // Drop in the background
        dropdirectory = getDirectory();

        // What is being done (move,copy,link)
        dropaction = inquireDNDAction();

        // We will open up a folder if we can hover over it for a while
        if ((0 <= index) && isItemDirectory(index))
        {
            // Set open up timer
            getApp()->addTimeout(this, ID_OPEN_TIMER, OPEN_INTERVAL);
            prevIndex = index;
            setItemMiniIcon(index, minifolderopenicon);
            setItemBigIcon(index, bigfolderopenicon);
            selectItem(index);

            // Directory where to drop, or directory to open up
            dropdirectory = getItemPathname(index);
        }

        // See if dropdirectory is writable
        if (xf_iswritable(dropdirectory))
        {
            acceptDrop(DRAG_ACCEPT);
        }
        return 1;
    }
    return 0;
}


// Set drag type to copy
long FileList::onCmdDragCopy(FXObject* sender, FXSelector sel, void* ptr)
{
    dropaction = DRAG_COPY;
    return 1;
}


// Set drag type to move
long FileList::onCmdDragMove(FXObject* sender, FXSelector sel, void* ptr)
{
    dropaction = DRAG_MOVE;
    return 1;
}


// Set drag type to symlink
long FileList::onCmdDragLink(FXObject* sender, FXSelector sel, void* ptr)
{
    dropaction = DRAG_LINK;
    return 1;
}


// Cancel drag action
long FileList::onCmdDragReject(FXObject* sender, FXSelector sel, void* ptr)
{
    dropaction = DRAG_REJECT;
    return 1;
}


// Handle drag-and-drop drop
long FileList::onDNDDrop(FXObject* sender, FXSelector sel, void* ptr)
{
    if (File::transferInProgress())
    {
        dropFinished(DRAG_REJECT);
        File::warnTransferInProgress(this);
        return 0;
    }

    FXuchar* data;
    FXuint len;
    FXbool showdialog = true;
    File* f = NULL;
    int ret;

    FXbool ask_before_copy = getApp()->reg().readUnsignedEntry("OPTIONS", "ask_before_copy", true);
    FXbool confirm_dnd = getApp()->reg().readUnsignedEntry("OPTIONS", "confirm_drag_and_drop", true);

    // Cancel open up timer
    getApp()->removeTimeout(this, ID_OPEN_TIMER);

    // Stop scrolling
    stopAutoScroll();

    // Perhaps target wants to deal with it
    if (IconList::onDNDDrop(sender, sel, ptr))
    {
        return 1;
    }

    // Check if control key or shift key were pressed
    FXbool ctrlshiftkey = false;

    if (ptr != NULL)
    {
        FXEvent* event = (FXEvent*)ptr;
        if (event->state & CONTROLMASK)
        {
            ctrlshiftkey = true;
        }
        if (event->state & SHIFTMASK)
        {
            ctrlshiftkey = true;
        }
    }

    // Get DND data
    // This is done before displaying the popup menu to fix a drag and drop problem
    // with Konqueror and Dolphin file managers
    FXbool dnd = getDNDData(FROM_DRAGNDROP, urilistType, data, len);

    int xx, yy, index = -1;

    // Display the dnd dialog if the control or shift key were not pressed
    if (confirm_dnd && !ctrlshiftkey)
    {
        // Get item index
        FXuint state;
        getCursorPosition(xx, yy, state);
        index = getItemAt(xx, yy);

        // Display a popup to select the drag type
        dropaction = DRAG_REJECT;
        FXMenuPane menu(this);
        int x, y;
        getRoot()->getCursorPosition(x, y, state);
        new FXMenuCommand(&menu, _("Copy Here"), minicopyicon, this, FileList::ID_DRAG_COPY);
        new FXMenuCommand(&menu, _("Move Here"), minimoveicon, this, FileList::ID_DRAG_MOVE);
        new FXMenuCommand(&menu, _("Link Here"), minilinktoicon, this, FileList::ID_DRAG_LINK);
        new FXMenuSeparator(&menu);
        new FXMenuCommand(&menu, _("Cancel"), NULL, this, FileList::ID_DRAG_REJECT);

        menu.create();
        menu.popup(NULL, x, y);
        getApp()->runModalWhileShown(&menu);
    }

    if (prevIndex != -1)
    {
        setItemMiniIcon(prevIndex, minifoldericon);
        setItemBigIcon(prevIndex, bigfoldericon);
        deselectItem(prevIndex);
        prevIndex = -1;
    }
    // Restore original directory
    setDirectory(orgdirectory);

    // Get uri-list of files being dropped
    if (dnd) // See comment upper
    {
        FXRESIZE(&data, FXuchar, len + 1);
        data[len] = '\0';
        char* p, * q;
        p = q = (char*)data;

        // Number of selected items
        FXString buf = p;
        int num = buf.contains('\n') + 1;

        // Possibly correct the number of selected items
        // because sometimes there is another '\n' at the end of the string
        int pos = buf.rfind('\n');
        if (pos == buf.length() - 1)
        {
            num = num - 1;
        }

        const FXDragAction action = dropaction;
        const FXString targetdir = dropdirectory;
        // File object
        if (action == DRAG_COPY)
        {
            f = new File(this, _("Copy Files"), COPY, num);
            f->create();
        }
        else if (action == DRAG_MOVE)
        {
            f = new File(this, _("Move Files"), MOVE, num);
            f->create();
        }
        else if (action == DRAG_LINK)
        {
            f = new File(this, _("Symlink Files"), SYMLINK, num);
            f->create();
        }
        else
        {
            // Deselect item
            if (index >= 0)
            {
                deselectItem(index);
            }
            FXFREE(&data);
            return 0;
        }

        // Release the source's drag grab before dispatching normal UI events in the worker wait loop.
        dropFinished(action);

        // Get total source size
        FXString hsourcesize;
        FXulong sourcesize = 0, tstart = 0;

        if (action == DRAG_COPY || action == DRAG_MOVE)
        {
            hsourcesize = f->sourcesize(buf, &sourcesize, true, targetdir);
            tstart = xf_getcurrenttime();

            // If action is cancelled in progress dialog
            if (f->isCancelled())
            {
                f->hideProgressDialog();
                if (action == DRAG_COPY)
                {
                    f->warnTransferCancelled(_("Copy file operation cancelled!"));
                }
                else
                {
                    f->warnTransferCancelled(_("Move file operation cancelled!"));
                }
                goto out;
            }
        }

        // Process sources
        while (*p)
        {
            while (*q && *q != '\r')
            {
                q++;
            }
            FXString url(p, q - p);
            FXString source(FXURL::decode(FXURL::fileFromURL(url)));
            FXString target(targetdir);
            FXString sourcedir = FXPath::directory(source);

            // File operation dialog, if needed
            if (((!confirm_dnd) | ctrlshiftkey) & ask_before_copy & showdialog)
            {
                f->hideProgressDialog();
                
                FXIcon* icon = NULL;
                FXString title, message;
                if (action == DRAG_COPY)
                {
                    title = _("Copy");
                    icon = bigcopyicon;
                    if (num == 1)
                    {
                        message = title + source;
                    }
                    else
                    {
                        message.format(_("Copy %s files/folders from: %s"), FXStringVal(num).text(),
                                       sourcedir.text());
                    }
                }
                else if (action == DRAG_MOVE)
                {
                    title = _("Move");
                    icon = bigmoveicon;
                    if (num == 1)
                    {
                        message = title + source;
                    }
                    else
                    {
                        message.format(_("Move %s files/folders from: %s"), FXStringVal(num).text(),
                                       sourcedir.text());
                    }
                }
                else if ((action == DRAG_LINK) && (num == 1))
                {
                    title = _("Symlink");
                    icon = biglinktoicon;
                    message = title + source;
                }

                InputDialog* dialog = new InputDialog(this, targetdir, message, title, _("To:"), icon);
                dialog->CursorEnd();
                int rc = dialog->execute();
                target = dialog->getText();
                target = xf_filepath(target);

                if (num > 1)
                {
                    showdialog = false;
                }
                delete dialog;
                if (!rc)
                {
                    delete f;
                    FXFREE(&data);
                    return 0;
                }
            }

            f->showProgressDialog();

            // Move the source file
            if (action == DRAG_MOVE)
            {

                // If target file is located at trash location, also create the corresponding trashinfo file
                // Do it silently and don't report any error if it fails
                FXbool use_trash_can = getApp()->reg().readUnsignedEntry("OPTIONS", "use_trash_can", true);
                if (use_trash_can && (FXPath::directory(target) == trashfileslocation))
                {
                    // Trash files path name
                    FXString trashpathname = xf_create_trashpathname(source, trashfileslocation);

                    // Adjust target name to get the _N suffix if any
                    FXString trashtarget = FXPath::directory(target) + PATHSEPSTRING + FXPath::name(trashpathname);

                    // Create trashinfo file
                    xf_create_trashinfo(source, trashpathname, trashfileslocation, trashinfolocation);

                    // Move source to trash target
                    ret = f->fmove(source, trashtarget, hsourcesize, sourcesize, tstart);
                }
                // Move source to target
                else
                {
                    ret = f->fmove(source, target, hsourcesize, sourcesize, tstart);
                }

                // If source file is located at trash location, try to also remove the corresponding
                // trashinfo file if it exists
                // Do it silently and don't report any error if it fails
                if (use_trash_can && ret && (source.left(trashfileslocation.length()) == trashfileslocation))
                {
                    FXString trashinfopathname = trashinfolocation + PATHSEPSTRING + FXPath::name(source) +
                                                 ".trashinfo";
                    unlink(trashinfopathname.text());
                }

                // An error has occurred
                if ((ret == 0) && !f->isCancelled())
                {
                    f->hideProgressDialog();
                    MessageBox::error(this, BOX_OK, _("Error"),
                                      _("An error has occurred during the move file operation!"));
                    break;
                }

                // If action is cancelled in progress dialog
                if (f->isCancelled())
                {
                    f->warnTransferCancelled(_("Move file operation cancelled!"));
                    break;
                }
            }
            // Copy the source file
            else if (action == DRAG_COPY)
            {
                // If target file is located at trash location, also create the corresponding trashinfo file
                // Do it silently and don't report any error if it fails
                FXbool use_trash_can = getApp()->reg().readUnsignedEntry("OPTIONS", "use_trash_can", true);
                if (use_trash_can && (FXPath::directory(target) == trashfileslocation))
                {
                    // Trash files path name
                    FXString trashpathname = xf_create_trashpathname(source, trashfileslocation);

                    // Adjust target name to get the _N suffix if any
                    FXString trashtarget = FXPath::directory(target) + PATHSEPSTRING + FXPath::name(trashpathname);

                    // Create trashinfo file
                    xf_create_trashinfo(source, trashpathname, trashfileslocation, trashinfolocation);

                    // Copy source to trash target
                    ret = f->copy(source, trashtarget, hsourcesize, sourcesize, tstart);
                }
                // Copy source to target
                else
                {
                    ret = f->copy(source, target, hsourcesize, sourcesize, tstart);
                }

                // An error has occurred
                if ((ret == 0) && !f->isCancelled())
                {
                    f->hideProgressDialog();
                    MessageBox::error(this, BOX_OK, _("Error"),
                                      _("An error has occurred during the copy file operation!"));
                    break;
                }

                // If action is cancelled in progress dialog
                if (f->isCancelled())
                {
                    f->warnTransferCancelled(_("Copy file operation cancelled!"));
                    break;
                }
            }
            // Link the source file (no progress dialog in this case)
            else if (action == DRAG_LINK)
            {
                // Link file
                f->symlink(source, target);
            }
            if (*q == '\r')
            {
                q += 2;
            }
            p = q;

        }
out:
        delete f;
        FXFREE(&data);

        // Refresh the destination even if its directory timestamps did not change.
        scan(true);
        return 1;
    }

    return 0;
}


// Somebody wants our dragged data
long FileList::onDNDRequest(FXObject* sender, FXSelector sel, void* ptr)
{
    FXEvent* event = (FXEvent*)ptr;
    FXuchar* data;
    FXuint len;

    // Perhaps the target wants to supply its own data
    if (IconList::onDNDRequest(sender, sel, ptr))
    {
        return 1;
    }

    // Return list of filenames as a uri-list
    if (event->target == urilistType)
    {
        if (!dragfiles.empty())
        {
            len = dragfiles.length();
            FXMEMDUP(&data, dragfiles.text(), FXuchar, len);
            setDNDData(FROM_DRAGNDROP, event->target, data, len);
        }
        return 1;
    }

    // Delete selected files
    if (event->target == deleteType)
    {
        return 1;
    }

    return 0;
}


// Start a drag operation
long FileList::onBeginDrag(FXObject* sender, FXSelector sel, void* ptr)
{
    int i;

    if (IconList::onBeginDrag(sender, sel, ptr))
    {
        return 1;
    }
    if (beginDrag(&urilistType, 1))
    {
        deselectDescendants();
        dragfiles = FXString::null;
        for (i = 0; i < getNumItems(); i++)
        {
            if (isItemSelected(i))
            {
                if (getItemFilename(i) == "..")
                {
                    deselectItem(i);
                }
                else
                {
                    dragfiles += FXURL::encode(::xf_filetouri(getItemFullPathname(i)));
                    dragfiles += "\r\n";
                }
            }
        }
        return 1;
    }
    return 0;
}


// End drag operation
long FileList::onEndDrag(FXObject* sender, FXSelector sel, void* ptr)
{
    if (IconList::onEndDrag(sender, sel, ptr))
    {
        return 1;
    }
    endDrag((didAccept() != DRAG_REJECT));
    setDragCursor(getDefaultCursor());
    dragfiles = FXString::null;
    return 1;
}


// Dragged stuff around
long FileList::onDragged(FXObject* sender, FXSelector sel, void* ptr)
{
    FXEvent* event = (FXEvent*)ptr;
    FXDragAction action;

    if (IconList::onDragged(sender, sel, ptr))
    {
        return 1;
    }
    action = DRAG_MOVE;

    if (event->state & CONTROLMASK)
    {
        action = DRAG_COPY;
    }
    if (event->state & SHIFTMASK)
    {
        action = DRAG_MOVE;
    }
    if ((event->state & CONTROLMASK) && (event->state & SHIFTMASK))
    {
        action = DRAG_LINK;
    }

    // If source directory is read-only, convert move action to copy
    if (!xf_iswritable(orgdirectory) && (action == DRAG_MOVE))
    {
        action = DRAG_COPY;
    }

    handleDrag(event->root_x, event->root_y, action);
    if (didAccept() != DRAG_REJECT)
    {
        if (action == DRAG_MOVE)
        {
            setDragCursor(getApp()->getDefaultCursor(DEF_DNDMOVE_CURSOR));
        }
        else if (action == DRAG_LINK)
        {
            setDragCursor(getApp()->getDefaultCursor(DEF_DNDLINK_CURSOR));
        }
        else
        {
            setDragCursor(getApp()->getDefaultCursor(DEF_DNDCOPY_CURSOR));
        }
    }
    else
    {
        setDragCursor(getApp()->getDefaultCursor(DEF_DNDSTOP_CURSOR));
    }
    return 1;
}


// Toggle hidden files display
long FileList::onCmdToggleHidden(FXObject*, FXSelector, void*)
{
    showHiddenFiles(!shownHiddenFiles());
    return 1;
}


// Close filter
long FileList::onCmdCloseFilter(FXObject*, FXSelector, void*)
{
    setPattern("*");
    onCmdRefresh(0, 0, 0);

    return 1;
}


// Toggle thumbnails display
long FileList::onCmdToggleThumbnails(FXObject*, FXSelector, void*)
{
    showThumbnails(!displaythumbnails);
    return 1;
}


// Update toggle thumbnails button
long FileList::onUpdToggleThumbnails(FXObject* sender, FXSelector, void*)
{
    if (shownThumbnails())
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Update toggle hidden files button
long FileList::onUpdToggleHidden(FXObject* sender, FXSelector, void*)
{
    if (shownHiddenFiles())
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Show hidden files
long FileList::onCmdShowHidden(FXObject*, FXSelector, void*)
{
    showHiddenFiles(true);
    return 1;
}


// Update show hidden files widget
long FileList::onUpdShowHidden(FXObject* sender, FXSelector, void*)
{
    if (shownHiddenFiles())
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Hide hidden files
long FileList::onCmdHideHidden(FXObject*, FXSelector, void*)
{
    showHiddenFiles(false);
    return 1;
}


// Update hide hidden files widget
long FileList::onUpdHideHidden(FXObject* sender, FXSelector, void*)
{
    if (!shownHiddenFiles())
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    }
    return 1;
}


// Move up one level
long FileList::onCmdDirectoryUp(FXObject*, FXSelector, void*)
{
    setFocus();
    setDirectory(FXPath::upLevel(directory), true, directory);
    return 1;
}


// Determine if we can still go up more
long FileList::onUpdDirectoryUp(FXObject* sender, FXSelector, void* ptr)
{
    FXuint msg = FXPath::isTopDirectory(directory) ? ID_DISABLE : ID_ENABLE;

    sender->handle(this, FXSEL(SEL_COMMAND, msg), ptr);
    return 1;
}


// Change pattern
long FileList::onCmdSetPattern(FXObject*, FXSelector, void* ptr)
{
    if (!ptr)
    {
        return 0;
    }
    setPattern((const char*)ptr);
    return 1;
}


// Update pattern
long FileList::onUpdSetPattern(FXObject* sender, FXSelector, void*)
{
    sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_SETVALUE), (void*)pattern.text());
    return 1;
}


// Sort by name
long FileList::onCmdSortByName(FXObject*, FXSelector, void*)
{
    name_index = getHeaderIndex(ID_COL_NAME);

    if (dirsfirst == false)
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingCaseMixNatural) ? descendingCaseMixNatural : ascendingCaseMixNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingMixNatural) ? descendingMixNatural : ascendingMixNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingCaseMix) ? descendingCaseMix : ascendingCaseMix;
            }
            else
            {
                sortfunc = (sortfunc == ascendingMix) ? descendingMix : ascendingMix;
            }            
        }
    }
    else
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingCaseNatural) ? descendingCaseNatural : ascendingCaseNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingNatural) ? descendingNatural : ascendingNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingCase) ? descendingCase : ascendingCase;
            }
            else
            {
                sortfunc = (sortfunc == ascending) ? descending : ascending;
            }
        }
    }
    setSortHeader(name_index);
    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByName(FXObject* sender, FXSelector, void*)
{
    name_index = getHeaderIndex(ID_COL_NAME);

    sender->handle(this,
                   (sortfunc == ascendingNatural || sortfunc == descendingNatural || sortfunc == ascendingCaseNatural ||
                    sortfunc == descendingCaseNatural || sortfunc == ascendingMixNatural || sortfunc == descendingMixNatural ||
                    sortfunc == ascendingCaseMixNatural || sortfunc == descendingCaseMixNatural ||
                    sortfunc == ascending || sortfunc == descending || sortfunc == ascendingCase ||
                    sortfunc == descendingCase || sortfunc == ascendingMix || sortfunc == descendingMix ||
                    sortfunc == ascendingCaseMix || sortfunc == descendingCaseMix) ?
                    FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    return 1;
}


// Sort by directory name (for search list)
long FileList::onCmdSortByDirName(FXObject*, FXSelector, void*)
{
    dirname_index = getHeaderIndex(ID_COL_DIRNAME);

    if (dirsfirst == false)
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingDirCaseMixNatural) ? descendingDirCaseMixNatural : ascendingDirCaseMixNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingDirMixNatural) ? descendingDirMixNatural : ascendingDirMixNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingDirCaseMixNatural) ? descendingDirCaseMixNatural : ascendingDirCaseMixNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingDirMixNatural) ? descendingDirMixNatural : ascendingDirMixNatural;
            }
        }
    }
    else
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingDirCaseNatural) ? descendingDirCaseNatural : ascendingDirCaseNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingDirNatural) ? descendingDirNatural : ascendingDirNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingDirCase) ? descendingDirCase : ascendingDirCase;
            }
            else
            {
                sortfunc = (sortfunc == ascendingDir) ? descendingDir : ascendingDir;
            }
        }
    }

    setSortHeader(dirname_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByDirName(FXObject* sender, FXSelector, void*)
{
    dirname_index = getHeaderIndex(ID_COL_DIRNAME);

    sender->handle(this, (sortfunc == ascendingDirNatural || sortfunc == descendingDirNatural || sortfunc == ascendingDirCaseNatural ||
                          sortfunc == descendingDirCaseNatural || sortfunc == ascendingDirMixNatural || sortfunc == descendingDirMixNatural ||
                          sortfunc == ascendingDirCaseMixNatural || sortfunc == descendingDirCaseMixNatural ||
                          sortfunc == ascendingDir || sortfunc == descendingDir || sortfunc == ascendingDirCase ||
                          sortfunc == descendingDirCase || sortfunc == ascendingDirMix ||
                          sortfunc == descendingDirMix || sortfunc == ascendingDirCaseMix ||
                          sortfunc == descendingDirCaseMix) ?
                          FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);
    return 1;
}


// Sort by type
long FileList::onCmdSortByType(FXObject*, FXSelector, void*)
{
    type_index = getHeaderIndex(ID_COL_TYPE);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingTypeMix) ? descendingTypeMix : ascendingTypeMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingType) ? descendingType : ascendingType;
    }

    setSortHeader(type_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByType(FXObject* sender, FXSelector, void*)
{
    type_index = getHeaderIndex(ID_COL_TYPE);

    sender->handle(this, (sortfunc == ascendingType || sortfunc == descendingType || sortfunc == ascendingTypeMix ||
                          sortfunc == descendingTypeMix) ?
                          FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_type", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by size
long FileList::onCmdSortBySize(FXObject*, FXSelector, void*)
{
    size_index = getHeaderIndex(ID_COL_SIZE);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingSizeMix) ? descendingSizeMix : ascendingSizeMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingSize) ? descendingSize : ascendingSize;
    }

    setSortHeader(size_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortBySize(FXObject* sender, FXSelector, void*)
{
    size_index = getHeaderIndex(ID_COL_SIZE);

    sender->handle(this, (sortfunc == ascendingSize || sortfunc == descendingSize || sortfunc == ascendingSizeMix ||
                          sortfunc == descendingSizeMix) ?
                          FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_size", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by ext
long FileList::onCmdSortByExt(FXObject*, FXSelector, void*)
{
    ext_index = getHeaderIndex(ID_COL_EXT);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingExtMix) ? descendingExtMix : ascendingExtMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingExt) ? descendingExt : ascendingExt;
    }

    setSortHeader(ext_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByExt(FXObject* sender, FXSelector, void*)
{
    ext_index = getHeaderIndex(ID_COL_EXT);

    sender->handle(this, (sortfunc == ascendingExt || sortfunc == descendingExt || sortfunc == ascendingExtMix ||
                          sortfunc == descendingExtMix) ?
                          FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_ext", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by original path
long FileList::onCmdSortByOrigpath(FXObject*, FXSelector, void*)
{
    origpath_index = getHeaderIndex(ID_COL_ORIGPATH);

    if (dirsfirst == false)
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingOrigpathCaseMixNatural) ? descendingOrigpathCaseMixNatural : ascendingOrigpathCaseMixNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingOrigpathMixNatural) ? descendingOrigpathMixNatural : ascendingOrigpathMixNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingOrigpathCaseMix) ? descendingOrigpathCaseMix : ascendingOrigpathCaseMix;
            }
            else
            {
                sortfunc = (sortfunc == ascendingOrigpathMix) ? descendingOrigpathMix : ascendingOrigpathMix;
            }
        }
    }
    else
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingOrigpathCaseNatural) ? descendingOrigpathCaseNatural : ascendingOrigpathCaseNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingOrigpathNatural) ? descendingOrigpathNatural : ascendingOrigpathNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingOrigpathCase) ? descendingOrigpathCase : ascendingOrigpathCase;
            }
            else
            {
                sortfunc = (sortfunc == ascendingOrigpath) ? descendingOrigpath : ascendingOrigpath;
            }
        }
    }

    setSortHeader(origpath_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByOrigpath(FXObject* sender, FXSelector, void*)
{
    origpath_index = getHeaderIndex(ID_COL_ORIGPATH);

    sender->handle(this, (sortfunc == ascendingOrigpathNatural || sortfunc == descendingOrigpathNatural ||
                   sortfunc == ascendingOrigpathCaseNatural || sortfunc == descendingOrigpathCaseNatural ||
                   sortfunc == ascendingOrigpathMixNatural || sortfunc == descendingOrigpathMixNatural ||
                   sortfunc == ascendingOrigpathCaseMixNatural || sortfunc == descendingOrigpathCaseMixNatural ||
                   sortfunc == ascendingOrigpath || sortfunc == descendingOrigpath ||
                   sortfunc == ascendingOrigpathCase || sortfunc == descendingOrigpathCase ||
                   sortfunc == ascendingOrigpathMix || sortfunc == descendingOrigpathMix ||
                   sortfunc == ascendingOrigpathCaseMix || sortfunc == descendingOrigpathCaseMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    if (!(options & FILELIST_SEARCH) && (getNumHeaders() == (int)nbColsTrash))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by deletion date
long FileList::onCmdSortByDeldate(FXObject*, FXSelector, void*)
{
    deldate_index = getHeaderIndex(ID_COL_DELDATE);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingDeldateMix) ? descendingDeldateMix : ascendingDeldateMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingDeldate) ? descendingDeldate : ascendingDeldate;
    }

    setSortHeader(deldate_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByDeldate(FXObject* sender, FXSelector, void*)
{
    deldate_index = getHeaderIndex(ID_COL_DELDATE);

    sender->handle(this, (sortfunc == ascendingDeldate || sortfunc == descendingDeldate ||
                   sortfunc == ascendingDeldateMix || sortfunc == descendingDeldateMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    if (!(options & FILELIST_SEARCH) && (getNumHeaders() == (int)nbColsTrash))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by date
long FileList::onCmdSortByDate(FXObject*, FXSelector, void*)
{
    date_index = getHeaderIndex(ID_COL_DATE);
    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingDateMix) ? descendingDateMix : ascendingDateMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingDate) ? descendingDate : ascendingDate;
    }

    setSortHeader(date_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByDate(FXObject* sender, FXSelector, void*)
{
    date_index = getHeaderIndex(ID_COL_DATE);

    sender->handle(this, (sortfunc == ascendingDate || sortfunc == descendingDate ||
                   sortfunc == ascendingDateMix || sortfunc == descendingDateMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_date", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by user
long FileList::onCmdSortByUser(FXObject*, FXSelector, void*)
{
    user_index = getHeaderIndex(ID_COL_USER);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingUserMix) ? descendingUserMix : ascendingUserMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingUser) ? descendingUser : ascendingUser;
    }

    setSortHeader(user_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByUser(FXObject* sender, FXSelector, void*)
{
    user_index = getHeaderIndex(ID_COL_USER);

    sender->handle(this, (sortfunc == ascendingUser || sortfunc == descendingUser ||
                   sortfunc == ascendingUserMix || sortfunc == descendingUserMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_user", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by group
long FileList::onCmdSortByGroup(FXObject*, FXSelector, void*)
{
    group_index = getHeaderIndex(ID_COL_GROUP);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingGroupMix) ? descendingGroupMix : ascendingGroupMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingGroup) ? descendingGroup : ascendingGroup;
    }

    setSortHeader(group_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByGroup(FXObject* sender, FXSelector, void*)
{
    group_index = getHeaderIndex(ID_COL_GROUP);

    sender->handle(this, (sortfunc == ascendingGroup || sortfunc == descendingGroup ||
                   sortfunc == ascendingGroupMix || sortfunc == descendingGroupMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_group", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Sort by permissions
long FileList::onCmdSortByPerms(FXObject*, FXSelector, void*)
{
    perms_index = getHeaderIndex(ID_COL_PERMS);

    if (dirsfirst == false)
    {
        sortfunc = (sortfunc == ascendingPermsMix) ? descendingPermsMix : ascendingPermsMix;
    }
    else
    {
        sortfunc = (sortfunc == ascendingPerms) ? descendingPerms : ascendingPerms;
    }

    setSortHeader(perms_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByPerms(FXObject* sender, FXSelector, void*)
{
    perms_index = getHeaderIndex(ID_COL_PERMS);

    sender->handle(this, (sortfunc == ascendingPerms || sortfunc == descendingPerms ||
                   sortfunc == ascendingPermsMix || sortfunc == descendingPermsMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_perms", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }
    return 1;
}


// Sort by link
long FileList::onCmdSortByLink(FXObject*, FXSelector, void*)
{
    link_index = getHeaderIndex(ID_COL_LINK);

    if (dirsfirst == false)
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingLinkCaseMixNatural) ? descendingLinkCaseMixNatural : ascendingLinkCaseMixNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingLinkMixNatural) ? descendingLinkMixNatural : ascendingLinkMixNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingLinkCaseMix) ? descendingLinkCaseMix : ascendingLinkCaseMix;
            }
            else
            {
                sortfunc = (sortfunc == ascendingLinkMix) ? descendingLinkMix : ascendingLinkMix;
            }
        }
    }
    else
    {
        if (getNaturalSort() == true)
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingLinkCaseNatural) ? descendingLinkCaseNatural : ascendingLinkCaseNatural;
            }
            else
            {
                sortfunc = (sortfunc == ascendingLinkNatural) ? descendingLink : ascendingLinkNatural;
            }
        }
        else
        {
            if (getIgnoreCase() == true)
            {
                sortfunc = (sortfunc == ascendingLinkCase) ? descendingLinkCase : ascendingLinkCase;
            }
            else
            {
                sortfunc = (sortfunc == ascendingLink) ? descendingLink : ascendingLink;
            }
        }
    }

    setSortHeader(link_index);

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortByLink(FXObject* sender, FXSelector, void*)
{
    link_index = getHeaderIndex(ID_COL_LINK);

    sender->handle(this, (sortfunc == ascendingLinkNatural || sortfunc == descendingLinkNatural ||
                   sortfunc == ascendingLinkCaseNatural || sortfunc == descendingLinkCaseNatural ||
                   sortfunc == ascendingLinkMixNatural || sortfunc == descendingLinkMixNatural ||
                   sortfunc == ascendingLinkCaseMixNatural || sortfunc == descendingLinkCaseMixNatural ||
                   sortfunc == ascendingLink || sortfunc == descendingLink ||
                   sortfunc == ascendingLinkCase || sortfunc == descendingLinkCase ||
                   sortfunc == ascendingLinkMix || sortfunc == descendingLinkMix ||
                   sortfunc == ascendingLinkCaseMix || sortfunc == descendingLinkCaseMix) ?
                   FXSEL(SEL_COMMAND, ID_CHECK) : FXSEL(SEL_COMMAND, ID_UNCHECK), NULL);

    FXbool isShown = getApp()->reg().readUnsignedEntry("SETTINGS", "view_col_link", 1);

    if (isShown)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), NULL);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), NULL);
    }

    return 1;
}


// Reverse sort order
long FileList::onCmdSortReverse(FXObject*, FXSelector, void*)
{
    if (sortfunc == ascending)
    {
        sortfunc = descending;
    }
    else if (sortfunc == ascendingMix)
    {
        sortfunc = descendingMix;
    }
    else if (sortfunc == ascendingCase)
    {
        sortfunc = descendingCase;
    }
    else if (sortfunc == ascendingCaseMix)
    {
        sortfunc = descendingCaseMix;
    }
    else if (sortfunc == descending)
    {
        sortfunc = ascending;
    }
    else if (sortfunc == descendingMix)
    {
        sortfunc = ascendingMix;
    }
    else if (sortfunc == descendingCase)
    {
        sortfunc = ascendingCase;
    }
    else if (sortfunc == descendingCaseMix)
    {
        sortfunc = ascendingCaseMix;
    }
    else if (sortfunc == ascendingNatural)
    {
        sortfunc = descendingNatural;
    }
    else if (sortfunc == ascendingMixNatural)
    {
        sortfunc = descendingMixNatural;
    }
    else if (sortfunc == ascendingCaseNatural)
    {
        sortfunc = descendingCaseNatural;
    }
    else if (sortfunc == ascendingCaseMixNatural)
    {
        sortfunc = descendingCaseMixNatural;
    }
    else if (sortfunc == descendingNatural)
    {
        sortfunc = ascendingNatural;
    }
    else if (sortfunc == descendingMixNatural)
    {
        sortfunc = ascendingMixNatural;
    }
    else if (sortfunc == descendingCaseNatural)
    {
        sortfunc = ascendingCaseNatural;
    }
    else if (sortfunc == descendingCaseMixNatural)
    {
        sortfunc = ascendingCaseMixNatural;
    }
    else if (sortfunc == ascendingType)
    {
        sortfunc = descendingType;
    }
    else if (sortfunc == ascendingTypeMix)
    {
        sortfunc = descendingTypeMix;
    }
    else if (sortfunc == descendingType)
    {
        sortfunc = ascendingType;
    }
    else if (sortfunc == descendingTypeMix)
    {
        sortfunc = ascendingTypeMix;
    }
    else if (sortfunc == ascendingExt)
    {
        sortfunc = descendingExt;
    }
    else if (sortfunc == ascendingExtMix)
    {
        sortfunc = descendingExtMix;
    }
    else if (sortfunc == descendingExt)
    {
        sortfunc = ascendingExt;
    }
    else if (sortfunc == descendingExtMix)
    {
        sortfunc = ascendingExtMix;
    }
    else if (sortfunc == ascendingSize)
    {
        sortfunc = descendingSize;
    }
    else if (sortfunc == ascendingSizeMix)
    {
        sortfunc = descendingSizeMix;
    }
    else if (sortfunc == descendingSize)
    {
        sortfunc = ascendingSize;
    }
    else if (sortfunc == descendingSizeMix)
    {
        sortfunc = ascendingSizeMix;
    }
    else if (sortfunc == ascendingDate)
    {
        sortfunc = descendingDate;
    }
    else if (sortfunc == ascendingDateMix)
    {
        sortfunc = descendingDateMix;
    }
    else if (sortfunc == descendingDate)
    {
        sortfunc = ascendingDate;
    }
    else if (sortfunc == descendingDateMix)
    {
        sortfunc = ascendingDateMix;
    }
    else if (sortfunc == ascendingUser)
    {
        sortfunc = descendingUser;
    }
    else if (sortfunc == ascendingUserMix)
    {
        sortfunc = descendingUserMix;
    }
    else if (sortfunc == descendingUser)
    {
        sortfunc = ascendingUser;
    }
    else if (sortfunc == descendingUserMix)
    {
        sortfunc = ascendingUserMix;
    }
    else if (sortfunc == ascendingGroup)
    {
        sortfunc = descendingGroup;
    }
    else if (sortfunc == ascendingGroupMix)
    {
        sortfunc = descendingGroupMix;
    }
    else if (sortfunc == descendingGroup)
    {
        sortfunc = ascendingGroup;
    }
    else if (sortfunc == descendingGroupMix)
    {
        sortfunc = ascendingGroupMix;
    }
    else if (sortfunc == ascendingPerms)
    {
        sortfunc = descendingPerms;
    }
    else if (sortfunc == ascendingPermsMix)
    {
        sortfunc = descendingPermsMix;
    }
    else if (sortfunc == descendingPerms)
    {
        sortfunc = ascendingPerms;
    }
    else if (sortfunc == descendingPermsMix)
    {
        sortfunc = ascendingPermsMix;
    }
    else if (sortfunc == ascendingLink)
    {
        sortfunc = descendingLink;
    }
    else if (sortfunc == ascendingLinkMix)
    {
        sortfunc = descendingLinkMix;
    }
    else if (sortfunc == ascendingLinkCase)
    {
        sortfunc = descendingLinkCase;
    }
    else if (sortfunc == ascendingLinkCaseMix)
    {
        sortfunc = descendingLinkCaseMix;
    }
    else if (sortfunc == descendingLink)
    {
        sortfunc = ascendingLink;
    }
    else if (sortfunc == descendingLinkMix)
    {
        sortfunc = ascendingLinkMix;
    }
    else if (sortfunc == descendingLinkCase)
    {
        sortfunc = ascendingLinkCase;
    }
    else if (sortfunc == descendingLinkCaseMix)
    {
        sortfunc = ascendingLinkCaseMix;
    }
    else if (sortfunc == ascendingLinkNatural)
    {
        sortfunc = descendingLinkNatural;
    }
    else if (sortfunc == ascendingLinkMixNatural)
    {
        sortfunc = descendingLinkMixNatural;
    }
    else if (sortfunc == ascendingLinkCaseNatural)
    {
        sortfunc = descendingLinkCaseNatural;
    }
    else if (sortfunc == ascendingLinkCaseMixNatural)
    {
        sortfunc = descendingLinkCaseMixNatural;
    }
    else if (sortfunc == descendingLinkNatural)
    {
        sortfunc = ascendingLinkNatural;
    }
    else if (sortfunc == descendingLinkMixNatural)
    {
        sortfunc = ascendingLinkMixNatural;
    }
    else if (sortfunc == descendingLinkCaseNatural)
    {
        sortfunc = ascendingLinkCaseNatural;
    }
    else if (sortfunc == descendingLinkCaseMixNatural)
    {
        sortfunc = ascendingLinkCaseMixNatural;
    }
    else if (sortfunc == ascendingDir)
    {
        sortfunc = descendingDir;
    }
    else if (sortfunc == ascendingDirMix)
    {
        sortfunc = descendingDirMix;
    }
    else if (sortfunc == ascendingDirCase)
    {
        sortfunc = descendingDirCase;
    }
    else if (sortfunc == ascendingDirCaseMix)
    {
        sortfunc = descendingDirCaseMix;
    }
    else if (sortfunc == descendingDir)
    {
        sortfunc = ascendingDir;
    }
    else if (sortfunc == descendingDirMix)
    {
        sortfunc = ascendingDirMix;
    }
    else if (sortfunc == descendingDirCase)
    {
        sortfunc = ascendingDirCase;
    }
    else if (sortfunc == descendingDirCaseMix)
    {
        sortfunc = ascendingDirCaseMix;
    }
    else if (sortfunc == ascendingDirNatural)
    {
        sortfunc = descendingDirNatural;
    }
    else if (sortfunc == ascendingDirMixNatural)
    {
        sortfunc = descendingDirMixNatural;
    }
    else if (sortfunc == ascendingDirCaseNatural)
    {
        sortfunc = descendingDirCaseNatural;
    }
    else if (sortfunc == ascendingDirCaseMixNatural)
    {
        sortfunc = descendingDirCaseMixNatural;
    }
    else if (sortfunc == descendingDirNatural)
    {
        sortfunc = ascendingDirNatural;
    }
    else if (sortfunc == descendingDirMixNatural)
    {
        sortfunc = ascendingDirMixNatural;
    }
    else if (sortfunc == descendingDirCaseNatural)
    {
        sortfunc = ascendingDirCaseNatural;
    }
    else if (sortfunc == descendingDirCaseMixNatural)
    {
        sortfunc = ascendingDirCaseMixNatural;
    }
    else if (sortfunc == ascendingOrigpath)
    {
        sortfunc = descendingOrigpath;
    }
    else if (sortfunc == ascendingOrigpathMix)
    {
        sortfunc = descendingOrigpathMix;
    }
    else if (sortfunc == ascendingOrigpathCase)
    {
        sortfunc = descendingOrigpathCase;
    }
    else if (sortfunc == ascendingOrigpathCaseMix)
    {
        sortfunc = descendingOrigpathCaseMix;
    }
    else if (sortfunc == descendingOrigpath)
    {
        sortfunc = ascendingOrigpath;
    }
    else if (sortfunc == descendingOrigpathMix)
    {
        sortfunc = ascendingOrigpathMix;
    }
    else if (sortfunc == descendingOrigpathCase)
    {
        sortfunc = ascendingOrigpathCase;
    }
    else if (sortfunc == descendingOrigpathCaseMix)
    {
        sortfunc = ascendingOrigpathCaseMix;
    }
    else if (sortfunc == ascendingOrigpathNatural)
    {
        sortfunc = descendingOrigpathNatural;
    }
    else if (sortfunc == ascendingOrigpathMixNatural)
    {
        sortfunc = descendingOrigpathMixNatural;
    }
    else if (sortfunc == ascendingOrigpathCaseNatural)
    {
        sortfunc = descendingOrigpathCaseNatural;
    }
    else if (sortfunc == ascendingOrigpathCaseMixNatural)
    {
        sortfunc = descendingOrigpathCaseMixNatural;
    }
    else if (sortfunc == descendingOrigpathNatural)
    {
        sortfunc = ascendingOrigpathNatural;
    }
    else if (sortfunc == descendingOrigpathMixNatural)
    {
        sortfunc = ascendingOrigpathMixNatural;
    }
    else if (sortfunc == descendingOrigpathCaseNatural)
    {
        sortfunc = ascendingOrigpathCaseNatural;
    }
    else if (sortfunc == descendingOrigpathCaseMixNatural)
    {
        sortfunc = ascendingOrigpathCaseMixNatural;
    }
    else if (sortfunc == ascendingDeldate)
    {
        sortfunc = descendingDeldate;
    }
    else if (sortfunc == ascendingDeldateMix)
    {
        sortfunc = descendingDeldateMix;
    }
    else if (sortfunc == descendingDeldate)
    {
        sortfunc = ascendingDeldate;
    }
    else if (sortfunc == descendingDeldateMix)
    {
        sortfunc = ascendingDeldateMix;
    }
    else
    {
        sortfunc = ascendingCaseNatural;        
    }

    scan(true);
    return 1;
}


// Update sender
long FileList::onUpdSortReverse(FXObject* sender, FXSelector, void*)
{
    FXSelector selector = FXSEL(SEL_COMMAND, ID_UNCHECK);

    if (sortfunc == descending || sortfunc == descendingMix || sortfunc == descendingCase ||
        sortfunc == descendingCaseMix || sortfunc == descendingNatural || sortfunc == descendingMixNatural ||
        sortfunc == descendingCaseNatural || sortfunc == descendingCaseMixNatural ||
        sortfunc == descendingType || sortfunc == descendingTypeMix || sortfunc == descendingExt ||
        sortfunc == descendingExtMix || sortfunc == descendingSize || sortfunc == descendingSizeMix ||
        sortfunc == descendingDate || sortfunc == descendingDateMix || sortfunc == descendingUser ||
        sortfunc == descendingUserMix || sortfunc == descendingGroup || sortfunc == descendingGroupMix ||
        sortfunc == descendingPerms || sortfunc == descendingPermsMix || sortfunc == descendingLink ||
        sortfunc == descendingLinkMix || sortfunc == descendingLinkCase || sortfunc == descendingLinkCaseMix ||
        sortfunc == descendingDir || sortfunc == descendingLinkNatural || sortfunc == descendingLinkMixNatural ||
        sortfunc == descendingLinkCaseNatural || sortfunc == descendingLinkCaseMixNatural ||
        sortfunc == descendingDir || sortfunc == descendingDirMix || sortfunc == descendingDirCase ||
        sortfunc == descendingDirCaseMix || sortfunc == descendingDirNatural || sortfunc == descendingDirMixNatural ||
        sortfunc == descendingDirCaseNatural || sortfunc == descendingDirCaseMixNatural ||
        sortfunc == descendingOrigpath || sortfunc == descendingOrigpathMix || sortfunc == descendingOrigpathCase ||
        sortfunc == descendingOrigpathCaseMix || sortfunc == descendingOrigpathNatural ||
        sortfunc == descendingOrigpathMixNatural || sortfunc == descendingOrigpathCaseNatural ||
        sortfunc == descendingOrigpathCaseMixNatural || sortfunc == descendingDeldate ||
        sortfunc == descendingDeldateMix)

    sender->handle(this, selector, NULL);

    return 1;
}


// Natural sort order
long FileList::onCmdSortNatural(FXObject*, FXSelector, void*)
{
    naturalsort = !naturalsort;
    if (!applyNaturalSort())
    {
        sortfunc = naturalsort ? ascendingCaseNatural : ascendingCase;
    }

    scan(true);
    return 1;
}


long FileList::onUpdSortNatural(FXObject* sender, FXSelector, void*)
{   
    FXSelector selector = FXSEL(SEL_COMMAND, ID_UNCHECK);

    if (getNaturalSort() == true)
    {
        selector = FXSEL(SEL_COMMAND, ID_CHECK);
    }

    sender->handle(this, selector, NULL);

    return 1;
}


// Toggle case sensitivity
long FileList::onCmdSortCase(FXObject*, FXSelector, void*)
{
    setIgnoreCase(!getIgnoreCase());
    if (dirsfirst == false)
    {
        if (getIgnoreCase() == true)
        {
            if ((sortfunc == ascending) || (sortfunc == ascendingMix) ||
                (sortfunc == ascendingCase))
            {
                sortfunc = ascendingCaseMix;
            }
            else if ((sortfunc == descending) || (sortfunc == descendingMix) ||
                     (sortfunc == descendingCase))
            {
                sortfunc = descendingCaseMix;
            }
            else if ((sortfunc == ascendingDir) || (sortfunc == ascendingDirMix) ||
                     (sortfunc == ascendingDirCase))
            {
                sortfunc = ascendingDirCaseMix;
            }
            else if ((sortfunc == descendingDir) || (sortfunc == descendingDirMix) ||
                     (sortfunc == descendingDirCase))
            {
                sortfunc = descendingDirCaseMix;
            }
            else if ((sortfunc == ascendingLink) || (sortfunc == ascendingLinkMix) ||
                     (sortfunc == ascendingLinkCase))
            {
                sortfunc = ascendingLinkCaseMix;
            }
            else if ((sortfunc == descendingLink) || (sortfunc == descendingLinkMix) ||
                     (sortfunc == descendingLinkCase))
            {
                sortfunc = descendingLinkCaseMix;
            }
            else if ((sortfunc == ascendingOrigpath) || (sortfunc == ascendingOrigpathMix) ||
                     (sortfunc == ascendingOrigpathCase))
            {
                sortfunc = ascendingOrigpathCaseMix;
            }
            else if ((sortfunc == descendingOrigpath) || (sortfunc == descendingOrigpathMix) ||
                     (sortfunc == descendingOrigpathCase))
            {
                sortfunc = descendingOrigpathCaseMix;
            }
            else if ((sortfunc == ascendingNatural) || (sortfunc == ascendingMixNatural) ||
                (sortfunc == ascendingCaseNatural))
            {
                sortfunc = ascendingCaseMixNatural;
            }
            else if ((sortfunc == descendingNatural) || (sortfunc == descendingMixNatural) ||
                     (sortfunc == descendingCaseNatural))
            {
                sortfunc = descendingCaseMixNatural;
            }
            else if ((sortfunc == ascendingDirNatural) || (sortfunc == ascendingDirMixNatural) ||
                     (sortfunc == ascendingDirCaseNatural))
            {
                sortfunc = ascendingDirCaseMixNatural;
            }
            else if ((sortfunc == descendingDirNatural) || (sortfunc == descendingDirMixNatural) ||
                     (sortfunc == descendingDirCaseNatural))
            {
                sortfunc = descendingDirCaseMixNatural;
            }
            else if ((sortfunc == ascendingLinkNatural) || (sortfunc == ascendingLinkMixNatural) ||
                     (sortfunc == ascendingLinkCaseNatural))
            {
                sortfunc = ascendingLinkCaseMixNatural;
            }
            else if ((sortfunc == descendingLinkNatural) || (sortfunc == descendingLinkMixNatural) ||
                     (sortfunc == descendingLinkCaseNatural))
            {
                sortfunc = descendingLinkCaseMixNatural;
            }
            else if ((sortfunc == ascendingOrigpathNatural) || (sortfunc == ascendingOrigpathMixNatural) ||
                     (sortfunc == ascendingOrigpathCaseNatural))
            {
                sortfunc = ascendingOrigpathCaseMixNatural;
            }
            else if ((sortfunc == descendingOrigpathNatural) || (sortfunc == descendingOrigpathMixNatural) ||
                     (sortfunc == descendingOrigpathCaseNatural))
            {
                sortfunc = descendingOrigpathCaseMixNatural;
            }
        }
        else
        {
            if ((sortfunc == ascending) || (sortfunc == ascendingCase) ||
                (sortfunc == ascendingCaseMix))
            {
                sortfunc = ascendingMix;
            }
            else if ((sortfunc == descending) || (sortfunc == descendingCase) ||
                     (sortfunc == descendingCaseMix))
            {
                sortfunc = descendingMix;
            }
            else if ((sortfunc == ascendingDir) || (sortfunc == ascendingDirCase) ||
                     (sortfunc == ascendingDirCaseMix))
            {
                sortfunc = ascendingDirMix;
            }
            else if ((sortfunc == descendingDir) || (sortfunc == descendingDirCase) ||
                     (sortfunc == descendingDirCaseMix))
            {
                sortfunc = descendingDirMix;
            }
            else if ((sortfunc == ascendingLink) || (sortfunc == ascendingLinkCase) ||
                     (sortfunc == ascendingLinkCaseMix))
            {
                sortfunc = ascendingLinkMix;
            }
            else if ((sortfunc == descendingLink) || (sortfunc == descendingLinkCase) ||
                     (sortfunc == descendingLinkCaseMix))
            {
                sortfunc = descendingLinkMix;
            }
            else if ((sortfunc == ascendingOrigpath) || (sortfunc == ascendingOrigpathCase) ||
                     (sortfunc == ascendingOrigpathCaseMix))
            {
                sortfunc = ascendingOrigpathMix;
            }
            else if ((sortfunc == descendingOrigpath) || (sortfunc == descendingOrigpathCase) ||
                     (sortfunc == descendingOrigpathCaseMix))
            {
                sortfunc = descendingOrigpathMix;
            }
            else if ((sortfunc == ascendingNatural) || (sortfunc == ascendingCaseNatural) ||
                (sortfunc == ascendingCaseMixNatural))
            {
                sortfunc = ascendingMixNatural;
            }
            else if ((sortfunc == descendingNatural) || (sortfunc == descendingCaseNatural) ||
                     (sortfunc == descendingCaseMixNatural))
            {
                sortfunc = descendingMixNatural;
            }
            else if ((sortfunc == ascendingDirNatural) || (sortfunc == ascendingDirCaseNatural) ||
                     (sortfunc == ascendingDirCaseMixNatural))
            {
                sortfunc = ascendingDirMixNatural;
            }
            else if ((sortfunc == descendingDirNatural) || (sortfunc == descendingDirCaseNatural) ||
                     (sortfunc == descendingDirCaseMixNatural))
            {
                sortfunc = descendingDirMixNatural;
            }
            else if ((sortfunc == ascendingLinkNatural) || (sortfunc == ascendingLinkCaseNatural) ||
                     (sortfunc == ascendingLinkCaseMixNatural))
            {
                sortfunc = ascendingLinkMixNatural;
            }
            else if ((sortfunc == descendingLinkNatural) || (sortfunc == descendingLinkCaseNatural) ||
                     (sortfunc == descendingLinkCaseMixNatural))
            {
                sortfunc = descendingLinkMixNatural;
            }
            else if ((sortfunc == ascendingOrigpathNatural) || (sortfunc == ascendingOrigpathCaseNatural) ||
                     (sortfunc == ascendingOrigpathCaseMixNatural))
            {
                sortfunc = ascendingOrigpathMixNatural;
            }
            else if ((sortfunc == descendingOrigpathNatural) || (sortfunc == descendingOrigpathCaseNatural) ||
                     (sortfunc == descendingOrigpathCaseMixNatural))
            {
                sortfunc = descendingOrigpathMixNatural;
            }
        }
    }
    else
    {
        if (getIgnoreCase() == true)
        {
            if ((sortfunc == ascending) || (sortfunc == ascendingMix) ||
                (sortfunc == ascendingCaseMix))
            {
                sortfunc = ascendingCase;
            }
            else if ((sortfunc == descending) || (sortfunc == descendingMix) ||
                     (sortfunc == descendingCaseMix))
            {
                sortfunc = descendingCase;
            }

            else if ((sortfunc == ascendingDir) || (sortfunc == ascendingDirMix) ||
                     (sortfunc == ascendingDirCaseMix))
            {
                sortfunc = ascendingDirCase;
            }
            else if ((sortfunc == descendingDir) || (sortfunc == descendingDirMix) ||
                     (sortfunc == descendingDirCaseMix))
            {
                sortfunc = descendingDirCase;
            }
            else if ((sortfunc == ascendingLink) || (sortfunc == ascendingLinkMix) ||
                     (sortfunc == ascendingLinkCaseMix))
            {
                sortfunc = ascendingLinkCase;
            }
            else if ((sortfunc == descendingLink) || (sortfunc == descendingLinkMix) ||
                     (sortfunc == descendingLinkCaseMix))
            {
                sortfunc = descendingLinkCase;
            }
            else if ((sortfunc == ascendingOrigpath) || (sortfunc == ascendingOrigpathMix) ||
                     (sortfunc == ascendingOrigpathCaseMix))
            {
                sortfunc = ascendingOrigpathCase;
            }
            else if ((sortfunc == descendingOrigpath) || (sortfunc == descendingOrigpathMix) ||
                     (sortfunc == descendingOrigpathCaseMix))
            {
                sortfunc = descendingOrigpathCase;
            }
            else if ((sortfunc == ascendingNatural) || (sortfunc == ascendingMixNatural) ||
                (sortfunc == ascendingCaseMixNatural))
            {
                sortfunc = ascendingCaseNatural;
            }
            else if ((sortfunc == descendingNatural) || (sortfunc == descendingMixNatural) ||
                     (sortfunc == descendingCaseMixNatural))
            {
                sortfunc = descendingCaseNatural;
            }
            else if ((sortfunc == ascendingDirNatural) || (sortfunc == ascendingDirMixNatural) ||
                     (sortfunc == ascendingDirCaseMixNatural))
            {
                sortfunc = ascendingDirCaseNatural;
            }
            else if ((sortfunc == descendingDirNatural) || (sortfunc == descendingDirMixNatural) ||
                     (sortfunc == descendingDirCaseMixNatural))
            {
                sortfunc = descendingDirCaseNatural;
            }
            else if ((sortfunc == ascendingLinkNatural) || (sortfunc == ascendingLinkMixNatural) ||
                     (sortfunc == ascendingLinkCaseMixNatural))
            {
                sortfunc = ascendingLinkCaseNatural;
            }
            else if ((sortfunc == descendingLinkNatural) || (sortfunc == descendingLinkMixNatural) ||
                     (sortfunc == descendingLinkCaseMixNatural))
            {
                sortfunc = descendingLinkCaseNatural;
            }
            else if ((sortfunc == ascendingOrigpathNatural) || (sortfunc == ascendingOrigpathMixNatural) ||
                     (sortfunc == ascendingOrigpathCaseMixNatural))
            {
                sortfunc = ascendingOrigpathCaseNatural;
            }
            else if ((sortfunc == descendingOrigpathNatural) || (sortfunc == descendingOrigpathMixNatural) ||
                     (sortfunc == descendingOrigpathCaseMixNatural))
            {
                sortfunc = descendingOrigpathCaseNatural;
            }
        }
        else
        {
            if ((sortfunc == ascendingMix) || (sortfunc == ascendingCase) ||
                (sortfunc == ascendingCaseMix))
            {
                sortfunc = ascending;
            }
            else if ((sortfunc == descendingMix) || (sortfunc == descendingCase) ||
                     (sortfunc == descendingCaseMix))
            {
                sortfunc = descending;
            }
            else if ((sortfunc == ascendingDirMix) || (sortfunc == ascendingDirCase) ||
                     (sortfunc == ascendingDirCaseMix))
            {
                sortfunc = ascendingDir;
            }
            else if ((sortfunc == descendingDirMix) || (sortfunc == descendingDirCase) ||
                     (sortfunc == descendingDirCaseMix))
            {
                sortfunc = descendingDir;
            }
            else if ((sortfunc == ascendingLinkMix) || (sortfunc == ascendingLinkCase) ||
                     (sortfunc == ascendingLinkCaseMix))
            {
                sortfunc = ascendingLink;
            }
            else if ((sortfunc == descendingLinkMix) || (sortfunc == descendingLinkCase) ||
                     (sortfunc == descendingLinkCaseMix))
            {
                sortfunc = descendingLink;
            }
            else if ((sortfunc == ascendingOrigpathMix) || (sortfunc == ascendingOrigpathCase) ||
                     (sortfunc == ascendingOrigpathCaseMix))
            {
                sortfunc = ascendingOrigpath;
            }
            else if ((sortfunc == descendingOrigpathMix) || (sortfunc == descendingOrigpathCase) ||
                     (sortfunc == descendingOrigpathCaseMix))
            {
                sortfunc = descendingOrigpath;
            }
            else if ((sortfunc == ascendingMixNatural) || (sortfunc == ascendingCaseNatural) ||
                (sortfunc == ascendingCaseMixNatural))
            {
                sortfunc = ascendingNatural;
            }
            else if ((sortfunc == descendingMixNatural) || (sortfunc == descendingCaseNatural) ||
                     (sortfunc == descendingCaseMixNatural))
            {
                sortfunc = descendingNatural;
            }
            else if ((sortfunc == ascendingDirMixNatural) || (sortfunc == ascendingDirCaseNatural) ||
                     (sortfunc == ascendingDirCaseMixNatural))
            {
                sortfunc = ascendingDirNatural;
            }
            else if ((sortfunc == descendingDirMixNatural) || (sortfunc == descendingDirCaseNatural) ||
                     (sortfunc == descendingDirCaseMixNatural))
            {
                sortfunc = descendingDirNatural;
            }
            else if ((sortfunc == ascendingLinkMixNatural) || (sortfunc == ascendingLinkCaseNatural) ||
                     (sortfunc == ascendingLinkCaseMixNatural))
            {
                sortfunc = ascendingLinkNatural;
            }
            else if ((sortfunc == descendingLinkMixNatural) || (sortfunc == descendingLinkCaseNatural) ||
                     (sortfunc == descendingLinkCaseMixNatural))
            {
                sortfunc = descendingLinkNatural;
            }
            else if ((sortfunc == ascendingOrigpathMixNatural) || (sortfunc == ascendingOrigpathCaseNatural) ||
                     (sortfunc == ascendingOrigpathCaseMixNatural))
            {
                sortfunc = ascendingOrigpathNatural;
            }
            else if ((sortfunc == descendingOrigpathMixNatural) || (sortfunc == descendingOrigpathCaseNatural) ||
                     (sortfunc == descendingOrigpathCaseMixNatural))
            {
                sortfunc = descendingOrigpathNatural;
            }
        }
    }
    scan(true);
    return 1;
}


// Update case sensitivity
long FileList::onUpdSortCase(FXObject* sender, FXSelector, void* ptr)
{
    if ((sortfunc == ascendingNatural) || (sortfunc == descendingNatural) || (sortfunc == ascendingMixNatural) ||
        (sortfunc == descendingMixNatural) || (sortfunc == ascendingCaseNatural) || (sortfunc == descendingCaseNatural) ||
        (sortfunc == ascendingCaseMixNatural) || (sortfunc == descendingCaseMixNatural) ||
        (sortfunc == ascending) || (sortfunc == descending) || (sortfunc == ascendingMix) ||
        (sortfunc == descendingMix) || (sortfunc == ascendingCase) || (sortfunc == descendingCase) ||
        (sortfunc == ascendingCaseMix) || (sortfunc == descendingCaseMix))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), ptr);

        if (getIgnoreCase() == true)
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), ptr);
        }
        else
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), ptr);
        }
    }
    else if ((sortfunc == ascendingDirNatural) || (sortfunc == descendingDirNatural) || (sortfunc == ascendingDirMixNatural) ||
             (sortfunc == descendingDirMixNatural) || (sortfunc == ascendingDirCaseNatural) || (sortfunc == descendingDirCaseNatural) ||
             (sortfunc == ascendingDirCaseMixNatural) || (sortfunc == descendingDirCaseMixNatural) ||
             (sortfunc == ascendingDir) || (sortfunc == descendingDir) || (sortfunc == ascendingDirMix) ||
             (sortfunc == descendingDirMix) || (sortfunc == ascendingDirCase) || (sortfunc == descendingDirCase) ||
             (sortfunc == ascendingDirCaseMix) || (sortfunc == descendingDirCaseMix))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), ptr);

        if (getIgnoreCase() == true)
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), ptr);
        }
        else
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), ptr);
        }
    }
    else if ((sortfunc == ascendingLinkNatural) || (sortfunc == descendingLinkNatural) || (sortfunc == ascendingLinkMixNatural) ||
             (sortfunc == descendingLinkMixNatural) || (sortfunc == ascendingLinkCaseNatural) || (sortfunc == descendingLinkCaseNatural) ||
             (sortfunc == ascendingLinkCaseMixNatural) || (sortfunc == descendingLinkCaseMixNatural) ||
             (sortfunc == ascendingLink) || (sortfunc == descendingLink) || (sortfunc == ascendingLinkMix) ||
             (sortfunc == descendingLinkMix) || (sortfunc == ascendingLinkCase) || (sortfunc == descendingLinkCase) ||
             (sortfunc == ascendingLinkCaseMix) || (sortfunc == descendingLinkCaseMix))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), ptr);

        if (getIgnoreCase() == true)
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), ptr);
        }
        else
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), ptr);
        }
    }
    else if ((sortfunc == ascendingOrigpathNatural) || (sortfunc == descendingOrigpathNatural) ||
             (sortfunc == ascendingOrigpathMixNatural) || (sortfunc == descendingOrigpathMixNatural) ||
             (sortfunc == ascendingOrigpathCaseNatural) || (sortfunc == descendingOrigpathCaseNatural) ||
             (sortfunc == ascendingOrigpathCaseMixNatural) || (sortfunc == descendingOrigpathCaseMixNatural) ||
             (sortfunc == ascendingOrigpath) || (sortfunc == descendingOrigpath) ||
             (sortfunc == ascendingOrigpathMix) || (sortfunc == descendingOrigpathMix) ||
             (sortfunc == ascendingOrigpathCase) || (sortfunc == descendingOrigpathCase) ||
             (sortfunc == ascendingOrigpathCaseMix) || (sortfunc == descendingOrigpathCaseMix))
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_ENABLE), ptr);

        if (getIgnoreCase() == true)
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), ptr);
        }
        else
        {
            sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), ptr);
        }
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, FXWindow::ID_DISABLE), ptr);
    }

    return 1;
}


// Toggle directories first
long FileList::onCmdDirsFirst(FXObject*, FXSelector, void*)
{
    dirsfirst = !dirsfirst;
    if (dirsfirst == false)
    {
        if (sortfunc == ascending)
        {
            sortfunc = ascendingMix;
        }
        else if (sortfunc == descending)
        {
            sortfunc = descendingMix;
        }
        else if (sortfunc == ascendingCase)
        {
            sortfunc = ascendingCaseMix;
        }
        else if (sortfunc == descendingCase)
        {
            sortfunc = descendingCaseMix;
        }
        else if (sortfunc == ascendingNatural)
        {
            sortfunc = ascendingMixNatural;
        }
        else if (sortfunc == descendingNatural)
        {
            sortfunc = descendingMixNatural;
        }
        else if (sortfunc == ascendingCaseNatural)
        {
            sortfunc = ascendingCaseMixNatural;
        }
        else if (sortfunc == descendingCaseNatural)
        {
            sortfunc = descendingCaseMixNatural;
        }
        else if (sortfunc == ascendingType)
        {
            sortfunc = ascendingTypeMix;
        }
        else if (sortfunc == descendingType)
        {
            sortfunc = descendingTypeMix;
        }
        else if (sortfunc == ascendingExt)
        {
            sortfunc = ascendingExtMix;
        }
        else if (sortfunc == descendingExt)
        {
            sortfunc = descendingExtMix;
        }
        else if (sortfunc == ascendingSize)
        {
            sortfunc = ascendingSizeMix;
        }
        else if (sortfunc == descendingSize)
        {
            sortfunc = descendingSizeMix;
        }
        else if (sortfunc == ascendingDate)
        {
            sortfunc = ascendingDateMix;
        }
        else if (sortfunc == descendingDate)
        {
            sortfunc = descendingDateMix;
        }
        else if (sortfunc == ascendingUser)
        {
            sortfunc = ascendingUserMix;
        }
        else if (sortfunc == descendingUser)
        {
            sortfunc = descendingUserMix;
        }
        else if (sortfunc == ascendingGroup)
        {
            sortfunc = ascendingGroupMix;
        }
        else if (sortfunc == descendingGroup)
        {
            sortfunc = descendingGroupMix;
        }
        else if (sortfunc == ascendingPerms)
        {
            sortfunc = ascendingPermsMix;
        }
        else if (sortfunc == descendingPerms)
        {
            sortfunc = descendingPermsMix;
        }
        else if (sortfunc == ascendingLink)
        {
            sortfunc = ascendingLinkMix;
        }
        else if (sortfunc == descendingLink)
        {
            sortfunc = descendingLinkMix;
        }
        else if (sortfunc == ascendingLinkCase)
        {
            sortfunc = ascendingLinkCaseMix;
        }
        else if (sortfunc == descendingLinkCase)
        {
            sortfunc = descendingLinkCaseMix;
        }
        else if (sortfunc == ascendingDir)
        {
            sortfunc = ascendingDirMix;
        }
        else if (sortfunc == descendingDir)
        {
            sortfunc = descendingDirMix;
        }
        else if (sortfunc == ascendingDirCase)
        {
            sortfunc = ascendingDirCaseMix;
        }
        else if (sortfunc == descendingDirCase)
        {
            sortfunc = descendingDirCaseMix;
        }
        else if (sortfunc == ascendingOrigpath)
        {
            sortfunc = ascendingOrigpathMix;
        }
        else if (sortfunc == descendingOrigpath)
        {
            sortfunc = descendingOrigpathMix;
        }
        else if (sortfunc == ascendingOrigpathCase)
        {
            sortfunc = ascendingOrigpathCaseMix;
        }
        else if (sortfunc == descendingOrigpathCase)
        {
            sortfunc = descendingOrigpathCaseMix;
        }
        else if (sortfunc == ascendingLinkNatural)
        {
            sortfunc = ascendingLinkMixNatural;
        }
        else if (sortfunc == descendingLinkNatural)
        {
            sortfunc = descendingLinkMixNatural;
        }
        else if (sortfunc == ascendingLinkCaseNatural)
        {
            sortfunc = ascendingLinkCaseMixNatural;
        }
        else if (sortfunc == descendingLinkCaseNatural)
        {
            sortfunc = descendingLinkCaseMixNatural;
        }
        else if (sortfunc == ascendingDirNatural)
        {
            sortfunc = ascendingDirMixNatural;
        }
        else if (sortfunc == descendingDirNatural)
        {
            sortfunc = descendingDirMixNatural;
        }
        else if (sortfunc == ascendingDirCaseNatural)
        {
            sortfunc = ascendingDirCaseMixNatural;
        }
        else if (sortfunc == descendingDirCaseNatural)
        {
            sortfunc = descendingDirCaseMixNatural;
        }
        else if (sortfunc == ascendingOrigpathNatural)
        {
            sortfunc = ascendingOrigpathMixNatural;
        }
        else if (sortfunc == descendingOrigpathNatural)
        {
            sortfunc = descendingOrigpathMixNatural;
        }
        else if (sortfunc == ascendingOrigpathCaseNatural)
        {
            sortfunc = ascendingOrigpathCaseMixNatural;
        }
        else if (sortfunc == descendingOrigpathCaseNatural)
        {
            sortfunc = descendingOrigpathCaseMixNatural;
        }
        else if (sortfunc == ascendingDeldate)
        {
            sortfunc = ascendingDeldateMix;
        }
        else if (sortfunc == descendingDeldate)
        {
            sortfunc = descendingDeldateMix;
        }
    }
    else
    {
        if (sortfunc == ascendingMix)
        {
            sortfunc = ascending;
        }
        else if (sortfunc == descendingMix)
        {
            sortfunc = descending;
        }
        else if (sortfunc == ascendingCaseMix)
        {
            sortfunc = ascendingCase;
        }
        else if (sortfunc == descendingCaseMix)
        {
            sortfunc = descendingCase;
        }
        else if (sortfunc == ascendingMixNatural)
        {
            sortfunc = ascendingNatural;
        }
        else if (sortfunc == descendingMixNatural)
        {
            sortfunc = descendingNatural;
        }
        else if (sortfunc == ascendingCaseMixNatural)
        {
            sortfunc = ascendingCaseNatural;
        }
        else if (sortfunc == descendingCaseMixNatural)
        {
            sortfunc = descendingCaseNatural;
        }
        else if (sortfunc == ascendingTypeMix)
        {
            sortfunc = ascendingType;
        }
        else if (sortfunc == descendingTypeMix)
        {
            sortfunc = descendingType;
        }
        else if (sortfunc == ascendingExtMix)
        {
            sortfunc = ascendingExt;
        }
        else if (sortfunc == descendingExtMix)
        {
            sortfunc = descendingExt;
        }
        else if (sortfunc == ascendingSizeMix)
        {
            sortfunc = ascendingSize;
        }
        else if (sortfunc == descendingSizeMix)
        {
            sortfunc = descendingSize;
        }
        else if (sortfunc == ascendingDateMix)
        {
            sortfunc = ascendingDate;
        }
        else if (sortfunc == descendingDateMix)
        {
            sortfunc = descendingDate;
        }
        else if (sortfunc == ascendingUserMix)
        {
            sortfunc = ascendingUser;
        }
        else if (sortfunc == descendingUserMix)
        {
            sortfunc = descendingUser;
        }
        else if (sortfunc == ascendingGroupMix)
        {
            sortfunc = ascendingGroup;
        }
        else if (sortfunc == descendingGroupMix)
        {
            sortfunc = descendingGroup;
        }
        else if (sortfunc == ascendingPermsMix)
        {
            sortfunc = ascendingPerms;
        }
        else if (sortfunc == descendingPermsMix)
        {
            sortfunc = descendingPerms;
        }
        else if (sortfunc == ascendingLinkMix)
        {
            sortfunc = ascendingLink;
        }
        else if (sortfunc == descendingLinkMix)
        {
            sortfunc = descendingLink;
        }
        else if (sortfunc == ascendingLinkCaseMix)
        {
            sortfunc = ascendingLinkCase;
        }
        else if (sortfunc == descendingLinkCaseMix)
        {
            sortfunc = descendingLinkCase;
        }
        else if (sortfunc == ascendingDirMix)
        {
            sortfunc = ascendingDir;
        }
        else if (sortfunc == descendingDirMix)
        {
            sortfunc = descendingDir;
        }
        else if (sortfunc == ascendingDirCaseMix)
        {
            sortfunc = ascendingDirCase;
        }
        else if (sortfunc == descendingDirCaseMix)
        {
            sortfunc = descendingDirCase;
        }
        else if (sortfunc == ascendingOrigpathMix)
        {
            sortfunc = ascendingOrigpath;
        }
        else if (sortfunc == descendingOrigpathMix)
        {
            sortfunc = descendingOrigpath;
        }
        else if (sortfunc == ascendingOrigpathCaseMix)
        {
            sortfunc = ascendingOrigpathCase;
        }
        else if (sortfunc == descendingOrigpathCaseMix)
        {
            sortfunc = descendingOrigpathCase;
        }
        else if (sortfunc == ascendingLinkMixNatural)
        {
            sortfunc = ascendingLinkNatural;
        }
        else if (sortfunc == descendingLinkMixNatural)
        {
            sortfunc = descendingLinkNatural;
        }
        else if (sortfunc == ascendingLinkCaseMixNatural)
        {
            sortfunc = ascendingLinkCaseNatural;
        }
        else if (sortfunc == descendingLinkCaseMixNatural)
        {
            sortfunc = descendingLinkCaseNatural;
        }
        else if (sortfunc == ascendingDirMixNatural)
        {
            sortfunc = ascendingDirNatural;
        }
        else if (sortfunc == descendingDirMixNatural)
        {
            sortfunc = descendingDirNatural;
        }
        else if (sortfunc == ascendingDirCaseMixNatural)
        {
            sortfunc = ascendingDirCaseNatural;
        }
        else if (sortfunc == descendingDirCaseMixNatural)
        {
            sortfunc = descendingDirCaseNatural;
        }
        else if (sortfunc == ascendingOrigpathMixNatural)
        {
            sortfunc = ascendingOrigpathNatural;
        }
        else if (sortfunc == descendingOrigpathMixNatural)
        {
            sortfunc = descendingOrigpathNatural;
        }
        else if (sortfunc == ascendingOrigpathCaseMixNatural)
        {
            sortfunc = ascendingOrigpathCaseNatural;
        }
        else if (sortfunc == descendingOrigpathCaseMixNatural)
        {
            sortfunc = descendingOrigpathCaseNatural;
        }
        else if (sortfunc == ascendingDeldateMix)
        {
            sortfunc = ascendingDeldate;
        }
        else if (sortfunc == descendingDeldateMix)
        {
            sortfunc = descendingDeldate;
        }
    }
    scan(true);
    return 1;
}


// Update directories first
long FileList::onUpdDirsFirst(FXObject* sender, FXSelector, void* ptr)
{
    if (dirsfirst == true)
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_CHECK), ptr);
    }
    else
    {
        sender->handle(this, FXSEL(SEL_COMMAND, ID_UNCHECK), ptr);
    }

    return 1;
}


// Clicked header button
long FileList::onCmdHeader(FXObject*, FXSelector, void* ptr)
{
    FXuint index = (FXuint)(FXuval)ptr;

    handle(this, FXSEL(SEL_COMMAND, getHeaderId(index)), NULL);

    setSortHeader(index);

    // Limit header size
    if ((FXuint)getHeaderSize(getHeaderIndex(ID_COL_NAME)) < MIN_NAME_SIZE)
    {
        setHeaderSize((FXuint)getHeaderIndex(ID_COL_NAME), MIN_NAME_SIZE);
    }
    if ((FXuint)getHeaderSize(getHeaderIndex(ID_COL_NAME)) > MAX_NAME_SIZE)
    {
        setHeaderSize((FXuint)getHeaderIndex(ID_COL_NAME), MAX_NAME_SIZE);
    }

    return 1;
}


// Update header button
long FileList::onUpdHeader(FXObject*, FXSelector, void* ptr)
{
    // Set arrow on header, depending on the sort function

    // Column always displayed
    header->setArrowDir(getHeaderIndex(ID_COL_NAME), (sortfunc == ascending || sortfunc == ascendingCase ||
                        sortfunc == ascendingMix || sortfunc == ascendingCaseMix ||
                        sortfunc == ascendingNatural || sortfunc == ascendingCaseNatural ||
                        sortfunc == ascendingMixNatural || sortfunc == ascendingCaseMixNatural) ? false :
                        (sortfunc == descending || sortfunc == descendingCase ||
                        sortfunc == descendingMix || sortfunc == descendingCaseMix ||
                        sortfunc == descendingNatural || sortfunc == descendingCaseNatural ||
                        sortfunc == descendingMixNatural || sortfunc == descendingCaseMixNatural) ? true : MAYBE);         // Name

    if (getHeaderIndex(ID_COL_SIZE) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_SIZE), (sortfunc == ascendingSize || sortfunc == ascendingSizeMix) ?
                            false : (sortfunc == descendingSize || sortfunc == descendingSizeMix) ? true : MAYBE);         // Size
    }

    if (getHeaderIndex(ID_COL_TYPE) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_TYPE), (sortfunc == ascendingType || sortfunc == ascendingTypeMix) ?
                            false : (sortfunc == descendingType || sortfunc == descendingTypeMix) ? true : MAYBE);         // Type
    }

    if (getHeaderIndex(ID_COL_EXT) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_EXT), (sortfunc == ascendingExt || sortfunc == ascendingExtMix) ?
                            false : (sortfunc == descendingExt || sortfunc == descendingExtMix)  ? true : MAYBE);          // Extension
    }

    if (getHeaderIndex(ID_COL_DATE) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_DATE), (sortfunc == ascendingDate || sortfunc == ascendingDateMix) ?
                            false : (sortfunc == descendingDate || sortfunc == descendingDateMix) ? true : MAYBE);         // Date
    }

    if (getHeaderIndex(ID_COL_USER) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_USER), (sortfunc == ascendingUser || sortfunc == ascendingUserMix) ?
                            false : (sortfunc == descendingUser || sortfunc == descendingUserMix) ? true : MAYBE);         // User
    }

    if (getHeaderIndex(ID_COL_GROUP) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_GROUP), (sortfunc == ascendingGroup || sortfunc == ascendingGroupMix) ?
                            false : (sortfunc == descendingGroup || sortfunc == descendingGroupMix) ? true : MAYBE);       // Group
    }

    if (getHeaderIndex(ID_COL_PERMS) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_PERMS), (sortfunc == ascendingPerms || sortfunc == ascendingPermsMix)  ?
                            false : (sortfunc == descendingPerms || sortfunc == descendingPermsMix) ? true : MAYBE);       // Permissions
    }

    if (getHeaderIndex(ID_COL_LINK) >= 0)
    {
        header->setArrowDir(getHeaderIndex(ID_COL_LINK), (sortfunc == ascendingLink || sortfunc == ascendingLinkCase ||
                            sortfunc == ascendingLinkMix || sortfunc == ascendingLinkCaseMix ||
                            sortfunc == ascendingLinkNatural || sortfunc == ascendingLinkCaseNatural ||
                            sortfunc == ascendingLinkMixNatural || sortfunc == ascendingLinkCaseMixNatural)  ? false :
                            (sortfunc == descendingLink || sortfunc == descendingLinkCase ||
                            sortfunc == descendingLinkMix || sortfunc == descendingLinkCaseMix ||
                            sortfunc == descendingLinkNatural || sortfunc == descendingLinkCaseNatural ||
                            sortfunc == descendingLinkMixNatural || sortfunc == descendingLinkCaseMixNatural) ? true : MAYBE);   // Link
    }

    if (options & FILELIST_SEARCH)
    {
        // Column always displayed in a search list
        header->setArrowDir(getHeaderIndex(ID_COL_DIRNAME), (sortfunc == ascendingDir || sortfunc == ascendingDirCase ||
                            sortfunc == ascendingDirMix || sortfunc == ascendingDirCaseMix ||
                            sortfunc == ascendingDirNatural || sortfunc == ascendingDirCaseNatural ||
                            sortfunc == ascendingDirMixNatural || sortfunc == ascendingDirCaseMixNatural)  ? false :
                            (sortfunc == descendingDir || sortfunc == descendingDirCase ||
                            sortfunc == descendingDirMix || sortfunc == descendingDirCaseMix ||
                            sortfunc == descendingDirNatural || sortfunc == descendingDirCaseNatural ||
                            sortfunc == descendingDirMixNatural || sortfunc == descendingDirCaseMixNatural) ? true : MAYBE);  // Dir Name
    }
    else
    {
        // Columns always displayed in a file list, when in Trash
        if (!(options & FILELIST_SEARCH) && (getNumHeaders() == (int)nbColsTrash))
        {
            header->setArrowDir(getHeaderIndex(ID_COL_ORIGPATH), (sortfunc == ascendingOrigpath ||
                                sortfunc == ascendingOrigpathCase || sortfunc == ascendingOrigpathMix ||
                                sortfunc == ascendingOrigpathCaseMix || sortfunc == ascendingOrigpathNatural ||
                                sortfunc == ascendingOrigpathCaseNatural || sortfunc == ascendingOrigpathMixNatural ||
                                sortfunc == ascendingOrigpathCaseMixNatural)  ? false :
                                (sortfunc == descendingOrigpath || sortfunc == descendingOrigpathCase ||
                                sortfunc == descendingOrigpathMix || sortfunc == descendingOrigpathCaseMix ||
                                sortfunc == descendingOrigpathNatural || sortfunc == descendingOrigpathCaseNatural ||
                                sortfunc == descendingOrigpathMixNatural || sortfunc == descendingOrigpathCaseMixNatural) ?
                                true : MAYBE);                                                                            // Original path

            origpath_size = unzoomedHeaderSize(getHeaderIndex(ID_COL_ORIGPATH));

            header->setArrowDir(getHeaderIndex(ID_COL_DELDATE), (sortfunc == ascendingDeldate ||
                                sortfunc == ascendingDeldateMix) ? false : (sortfunc == descendingDeldate ||
                                sortfunc == descendingDeldateMix) ? true : MAYBE);                                        // Deletion date

            deldate_size = unzoomedHeaderSize(getHeaderIndex(ID_COL_DELDATE));
        }
    }

    // Set sort header, depending on the sort function
    if ((sortfunc == ascending) || (sortfunc == ascendingCase) || (sortfunc == ascendingMix) ||
        (sortfunc == ascendingCaseMix) ||
        (sortfunc == descending) || (sortfunc == descendingCase) || (sortfunc == descendingMix) ||
        (sortfunc == descendingCaseMix) ||
        (sortfunc == ascendingNatural) || (sortfunc == ascendingCaseNatural) || (sortfunc == ascendingMixNatural) ||
        (sortfunc == ascendingCaseMixNatural) ||
        (sortfunc == descendingNatural) || (sortfunc == descendingCaseNatural) || (sortfunc == descendingMixNatural) ||
        (sortfunc == descendingCaseMixNatural))
    {
        setSortHeader(getHeaderIndex(ID_COL_NAME));
    }
    else if ((sortfunc == ascendingDir) || (sortfunc == ascendingDirCase) || (sortfunc == ascendingDirMix) ||
             (sortfunc == ascendingDirCaseMix) ||
             (sortfunc == descendingDir) || (sortfunc == descendingDirCase) || (sortfunc == descendingDirMix) ||
             (sortfunc == descendingDirCaseMix) ||
             (sortfunc == ascendingDirNatural) || (sortfunc == ascendingDirCaseNatural) || (sortfunc == ascendingDirMixNatural) ||
             (sortfunc == ascendingDirCaseMixNatural) ||
             (sortfunc == descendingDirNatural) || (sortfunc == descendingDirCaseNatural) || (sortfunc == descendingDirMixNatural) ||
             (sortfunc == descendingDirCaseMixNatural))
    {
        setSortHeader(getHeaderIndex(ID_COL_DIRNAME));
    }
    else if ((sortfunc == ascendingSize) || (sortfunc == ascendingSizeMix) || (sortfunc == descendingSize) ||
             (sortfunc == descendingSizeMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_SIZE));
    }
    else if ((sortfunc == ascendingType) || (sortfunc == ascendingTypeMix) || (sortfunc == descendingType) ||
             (sortfunc == descendingTypeMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_TYPE));
    }
    else if ((sortfunc == ascendingExt) || (sortfunc == ascendingExtMix) || (sortfunc == descendingExt) ||
             (sortfunc == descendingExtMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_EXT));
    }
    else if ((sortfunc == ascendingDate) || (sortfunc == ascendingDateMix) || (sortfunc == descendingDate) ||
             (sortfunc == descendingDateMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_DATE));
    }
    else if ((sortfunc == ascendingUser) || (sortfunc == ascendingUserMix) || (sortfunc == descendingUser) ||
             (sortfunc == descendingUserMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_USER));
    }
    else if ((sortfunc == ascendingGroup) || (sortfunc == ascendingGroupMix) || (sortfunc == descendingGroup) ||
             (sortfunc == descendingGroupMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_GROUP));
    }
    else if ((sortfunc == ascendingPerms) || (sortfunc == ascendingPermsMix) || (sortfunc == descendingPerms) ||
             (sortfunc == descendingPermsMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_PERMS));
    }
    else if ((sortfunc == ascendingLink) || (sortfunc == ascendingLinkCase) || (sortfunc == ascendingLinkMix) ||
             (sortfunc == ascendingLinkCaseMix) || (sortfunc == descendingLink) || (sortfunc == descendingLinkCase) ||
             (sortfunc == descendingLinkMix) || (sortfunc == descendingLinkCaseMix) ||
             (sortfunc == ascendingLinkNatural) || (sortfunc == ascendingLinkCaseNatural) || (sortfunc == ascendingLinkMixNatural) ||
             (sortfunc == ascendingLinkCaseMixNatural) || (sortfunc == descendingLinkNatural) || (sortfunc == descendingLinkCaseNatural) ||
             (sortfunc == descendingLinkMixNatural) || (sortfunc == descendingLinkCaseMixNatural))
    {
        setSortHeader(getHeaderIndex(ID_COL_LINK));
    }
    else if ((sortfunc == ascendingOrigpath) || (sortfunc == ascendingOrigpathCase) ||
             (sortfunc == ascendingOrigpathMix) || (sortfunc == ascendingOrigpathCaseMix) ||
             (sortfunc == descendingOrigpath) || (sortfunc == descendingOrigpathCase) ||
             (sortfunc == descendingOrigpathMix) || (sortfunc == descendingOrigpathCaseMix) ||
             (sortfunc == ascendingOrigpathNatural) || (sortfunc == ascendingOrigpathCaseNatural) ||
             (sortfunc == ascendingOrigpathMixNatural) || (sortfunc == ascendingOrigpathCaseMixNatural) ||
             (sortfunc == descendingOrigpathNatural) || (sortfunc == descendingOrigpathCaseNatural) ||
             (sortfunc == descendingOrigpathMixNatural) || (sortfunc == descendingOrigpathCaseMixNatural))
    {
        setSortHeader(getHeaderIndex(ID_COL_ORIGPATH));
    }
    else if ((sortfunc == ascendingDeldate) || (sortfunc == ascendingDeldateMix) ||
             (sortfunc == descendingDeldate) || (sortfunc == descendingDeldateMix))
    {
        setSortHeader(getHeaderIndex(ID_COL_DELDATE));
    }

    return 1;
}


/**
 * Compares fields of p and q, supposing they are single byte strings
 * without using the current locale.
 * @param  igncase    Ignore upper/lower-case?
 * @param  asc        Ascending?  If false is descending order
 * @param  jmp        Field to compare (separated with \t)
 *
 * @return 0 if equal, negative if p<q, positive if p>q
 * If jmp has an invalid value returns 0 and errno will be EINVAL
 */
static inline int compare_nolocale(char* p, char* q, FXbool igncase, FXbool asc, FXuint jmp)
{
    int retnames, ret = 0, i;

    // Compare names

    char* pp = p;
    char* qq = q;

    // Go to next '\t' or '\0'
    while (*pp != '\0' && *pp > '\t')
    {
        pp++;
    }

    while (*qq != '\0' && *qq > '\t')
    {
        qq++;
    }

    // Save characters at current position
    char pw = *pp;
    char qw = *qq;

    // Set characters to null, to stop comparison
    *pp = '\0';
    *qq = '\0';

    // Compare strings
    if (igncase)
    {
        retnames = comparecase(p, q);
    }
    else
    {
        retnames = compare(p, q);
    }

    // Restore saved characters
    *pp = pw;
    *qq = qw;

    // Name column
    if (jmp == 0)
    {
        ret = retnames;
        goto end;
    }

    // Other columns
    else if (jmp < NMAX_COLS + 2)
    {
        for (i = jmp; *pp && i; i -= (*pp++ == '\t'))
        {
        }
        for (i = jmp; *qq && i; i -= (*qq++ == '\t'))
        {
        }
    }

    // Error
    else
    {
        errno = EINVAL;
        return 0;
    }

    // This part between brackets to make the compiler happy!
    {
        char* sp = pp;
        char* sq = qq;

        // Find where to stop comparison
        while (*pp != '\0' && *pp > '\t')
        {
            pp++;
        }

        while (*qq != '\0' && *qq > '\t')
        {
            qq++;
        }

        // Save characters at current position
        pw = *pp;
        qw = *qq;

        // Set characters to null, to stop comparison
        *pp = '\0';
        *qq = '\0';

        // Compare strings
        if (igncase)
        {
            ret = comparecase(sp, sq);
        }
        else
        {
            ret = compare(sp, sq);
        }

        // Restore saved characters
        *pp = pw;
        *qq = qw;

        if (ret == 0)
        {
            ret = retnames;
        }
    }

end:

    // If descending flip
    if (!asc)
    {
        ret = ret * -1;
    }

    return ret;
}


/**
 * Compares fields of p and q, supposing they are wide strings
 * and using the current locale.
 * @param  igncase    Ignore upper/lower-case?
 * @param  asc        Ascending?  If false is descending order
 * @param  jmp        Field to compare (separated with \t)
 *
 * @return 0 if equal, negative if p<q, positive if p>q
 * If jmp has an invalid value returns 0 and errno will be EINVAL
 */
static inline int compare_locale(wchar_t* p, wchar_t* q, FXbool igncase, FXbool asc, int jmp)
{
    int retnames, ret = 0, i;

    // Compare names

    wchar_t* pp = p;
    wchar_t* qq = q;

    // Go to next '\t' or '\0'
    while (*pp != '\0' && *pp > '\t')
    {
        pp++;
    }

    while (*qq != '\0' && *qq > '\t')
    {
        qq++;
    }

    // Save characters at current position
    wchar_t pw = *pp;
    wchar_t qw = *qq;

    // Set characters to null, to stop comparison
    *pp = '\0';
    *qq = '\0';

    // Compare wide strings
    if (igncase)
    {
        retnames = comparecase(p, q);
    }
    else
    {
        retnames = compare(p, q);
    }

    // Restore saved characters
    *pp = pw;
    *qq = qw;


    // Name column
    if (jmp == 0)
    {
        ret = retnames;
        goto end;
    }

    // Other columns
    else if (jmp < NMAX_COLS + 2)
    {
        for (i = jmp; *pp && i; i -= (*pp++ == '\t'))
        {
        }
        for (i = jmp; *qq && i; i -= (*qq++ == '\t'))
        {
        }
    }

    // Error
    else
    {
        errno = EINVAL;
        return 0;
    }

    // This part between brackets to make the compiler happy!
    {
        wchar_t* sp = pp;
        wchar_t* sq = qq;

        // Find where to stop comparison
        while (*pp != '\0' && *pp > '\t')
        {
            pp++;
        }

        while (*qq != '\0' && *qq > '\t')
        {
            qq++;
        }

        // Save characters at current position
        pw = *pp;
        qw = *qq;

        // Set characters to null, to stop comparison
        *pp = '\0';
        *qq = '\0';

        // Compare wide strings
        if (igncase)
        {
            ret = comparecase(sp, sq);
        }
        else
        {
            ret = compare(sp, sq);
        }

        // Restore saved characters
        *pp = pw;
        *qq = qw;

        if (ret == 0)
        {
            ret = retnames;
        }
    }

end:

    // If descending flip
    if (!asc)
    {
        ret = ret * -1;
    }

    return ret;
}


// Compare siblings with the selected sort function, keeping each subtree together.
int FileList::compareItems(const IconItem* pa, const IconItem* pb) const
{
    const FileItem* a = (const FileItem*)pa;
    const FileItem* b = (const FileItem*)pb;
    if (a == b)
    {
        return 0;
    }
    const FileItem* aa = a;
    const FileItem* bb = b;
    while (aa->treeDepth > bb->treeDepth && aa->parent)
    {
        aa = aa->parent;
    }
    while (bb->treeDepth > aa->treeDepth && bb->parent)
    {
        bb = bb->parent;
    }
    if (aa == bb)
    {
        return aa == a ? -1 : 1;
    }
    while (aa->parent != bb->parent)
    {
        aa = aa->parent;
        bb = bb->parent;
    }
    return sortfunc(aa, bb);
}


/**
 * Compares a field of pa with the same field of pb, if the fields are
 * equal compare by name
 * @param  igncase    Ignore upper/lower-case?
 * @param  asc        Ascending?  If false is descending order
 * @param  mixdir    Mix directories with files?
 * @param  jmp        Field to compare (separated with \t)
 *
 * @return 0 if equal, negative if pa<pb, positive if pa>pb
 * Requires to allocate some space, if there is no memory this
 * function returns 0 and errno will be ENOMEM
 * If jmp has an invalid value returns 0 and errno will be EINVAL
 */
int FileList::compare(const IconItem* pa, const IconItem* pb,
                      FXbool natsort, FXbool igncase, FXbool asc, FXbool mixdir, FXuint jmp)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;
    char* p = (char*)a->label.text();
    char* q = (char*)b->label.text();

    // Common cases
    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }

    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    if (!mixdir)
    {
        int diff = (int)b->isDirectory() - (int)a->isDirectory();
        if (diff)
        {
            return diff;
        }
    }

    if (natsort)
    {
        if (jmp >= NMAX_COLS + 2)
        {
            errno = EINVAL;
            return 0;
        }

        int result = 0;
        if (jmp != 0)
        {
            a->fieldSortKey.set(a->label.section('\t', jmp), igncase);
            b->fieldSortKey.set(b->label.section('\t', jmp), igncase);
            result = a->fieldSortKey.compare(b->fieldSortKey);
        }
        if (result == 0)
        {
            a->nameSortKey.set(a->label.section('\t', 0), igncase);
            b->nameSortKey.set(b->label.section('\t', 0), igncase);
            result = a->nameSortKey.compare(b->nameSortKey);
        }
        return asc ? result : -result;
    }

    // Prepare wide char strings
    wchar_t* wa = NULL;
    wchar_t* wb = NULL;
    size_t an, bn;
    an = mbstowcs(NULL, (const char*)p, 0);
    if (an == (size_t)-1)
    {
        return compare_nolocale(p, q, igncase, asc, jmp); // If error, fall back to no locale comparison
    }
    wa = (wchar_t*)calloc(an + 1, sizeof(wchar_t));
    if (wa == NULL)
    {
        errno = ENOMEM;
        return 0;
    }
    mbstowcs(wa, p, an + 1);
    bn = mbstowcs(NULL, (const char*)q, 0);
    if (bn == (size_t)-1)
    {
        free(wa);
        return compare_nolocale(p, q, igncase, asc, jmp); // If error, fall back to no locale comparison
    }
    wb = (wchar_t*)calloc(bn + 1, sizeof(wchar_t));
    if (wb == NULL)
    {
        errno = ENOMEM;
        free(wa);
        return 0;
    }
    mbstowcs(wb, q, bn + 1);

    // Perform comparison based on the current locale
    int ret = compare_locale(wa, wb, igncase, asc, jmp);

    // Free memory
    if (wa != NULL)
    {
        free(wa);
    }
    if (wb != NULL)
    {
        free(wb);
    }

    return ret;
}


// Compare file names
int FileList::ascending(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, name_index);
}


// Compare file names, mixing files and directories
int FileList::ascendingMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, name_index);
}


// Compare file names, case insensitive
int FileList::ascendingCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, false, name_index);
}


// Compare file names, case insensitive, mixing files and directories
int FileList::ascendingCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, true, name_index);
}


// Compare directory names
int FileList::ascendingDir(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, dirname_index);
}


// Compare directory names, mixing files and directories
int FileList::ascendingDirMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, dirname_index);
}


// Compare directory names, case insensitive
int FileList::ascendingDirCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, false, dirname_index);
}


// Compare directory names, case insensitive, mixing files and directories
int FileList::ascendingDirCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, true, dirname_index);
}


// Compare file names, natural sorting
int FileList::ascendingNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, false, name_index);
}


// Compare file names, mixing files and directories, natural sorting
int FileList::ascendingMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, true, name_index);
}


// Compare file names, case insensitive, natural sorting
int FileList::ascendingCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, false, name_index);
}


// Compare file names, case insensitive, mixing files and directories, natural sorting
int FileList::ascendingCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, true, name_index);
}


// Compare directory names, natural sorting
int FileList::ascendingDirNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, false, dirname_index);
}


// Compare directory names, mixing files and directories, natural sorting
int FileList::ascendingDirMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, true, dirname_index);
}


// Compare directory names, case insensitive, natural sorting
int FileList::ascendingDirCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, false, dirname_index);
}


// Compare directory names, case insensitive, mixing files and directories, natural sorting
int FileList::ascendingDirCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, true, dirname_index);
}


// Compare file types
int FileList::ascendingType(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, type_index);
}


// Compare file types, mixing files and directories
int FileList::ascendingTypeMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, type_index);
}


// Compare file extension
int FileList::ascendingExt(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, ext_index);
}


// Compare file extension, mixing files and directories
int FileList::ascendingExtMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, ext_index);
}


// Compare file size - Warning: only returns the sign of the comparison!!!
int FileList::ascendingSize(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    int sum = (int)b->isDirectory() + (int)a->isDirectory();

    if (diff)
    {
        return diff;
    }
    if (sum == 2)
    {
        if (a->itemcount != b->itemcount)
        {
            return a->itemcount < b->itemcount ? -1 : 1;
        }
        return ascendingCase(pa, pb);
    }

    FXlong l = a->size - b->size;
    if (l)
    {
        if (l >= 0)
        {
            return 1;
        }
        else
        {
            return -1;
        }
    }
    return ascendingCase(pa, pb);
}


// Compare file size - Warning: only returns the sign of the comparison!!!
// Mixing files and directories
int FileList::ascendingSizeMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();
    int adir = (int)a->isDirectory();
    int bdir = (int)b->isDirectory();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    if (adir && bdir)
    {
        if (a->itemcount != b->itemcount)
        {
            return a->itemcount < b->itemcount ? -1 : 1;
        }
        return ascendingCaseMix(pa, pb);
    }
    if (adir && !bdir)
    {
        return -1;
    }
    if (!adir && bdir)
    {
        return 1;
    }

    FXlong l = a->size - b->size;
    if (l)
    {
        if (l >= 0)
        {
            return 1;
        }
        else
        {
            return -1;
        }
    }
    return ascendingCaseMix(pa, pb);
}


// Compare file time
int FileList::ascendingDate(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    if (diff)
    {
        return diff;
    }

    FXlong l = (FXlong)a->date - (FXlong)b->date;
    if (l)
    {
        return l;
    }
    return ascendingCase(pa, pb);
}


// Compare file time, mixing files and directories
int FileList::ascendingDateMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    FXlong l = (FXlong)a->date - (FXlong)b->date;
    if (l)
    {
        return l;
    }
    return ascendingCaseMix(pa, pb);
}


// Compare file user
int FileList::ascendingUser(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, user_index);
}


// Compare file user, mixing files and directories
int FileList::ascendingUserMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, user_index);
}


// Compare file group
int FileList::ascendingGroup(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, group_index);
}


// Compare file group, mixing files and directories
int FileList::ascendingGroupMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, group_index);
}


// Compare file permissions
int FileList::ascendingPerms(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, perms_index);
}


// Compare file permissions, mixing files and directories
int FileList::ascendingPermsMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, perms_index);
}


// Compare link
int FileList::ascendingLink(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, link_index);
}


// Compare link, case insensitive
int FileList::ascendingLinkCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, false, link_index);
}


// Compare link, mixing files and directories
int FileList::ascendingLinkMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, link_index);
}


// Compare link, mixing files and directories, case insensitive
int FileList::ascendingLinkCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, true, link_index);
}


// Compare link, natural sorting
int FileList::ascendingLinkNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, false, link_index);
}


// Compare link, case insensitive, natural sorting
int FileList::ascendingLinkCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, false, link_index);
}


// Compare link, mixing files and directories, natural sorting
int FileList::ascendingLinkMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, true, link_index);
}


// Compare link, mixing files and directories, case insensitive, natural sorting
int FileList::ascendingLinkCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, true, link_index);
}


// Compare file deletion time
int FileList::ascendingDeldate(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    if (diff)
    {
        return diff;
    }
    FXlong l = (FXlong)a->deldate - (FXlong)b->deldate;
    if (l)
    {
        return l;
    }
    return ascendingCase(pa, pb);
}


// Compare file deletion time, mixing files and directories
int FileList::ascendingDeldateMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    FXlong l = (FXlong)a->deldate - (FXlong)b->deldate;
    if (l)
    {
        return l;
    }
    return ascendingCaseMix(pa, pb);
}


// Compare original path
int FileList::ascendingOrigpath(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, false, origpath_index);
}


// Compare original path, case insensitive
int FileList::ascendingOrigpathCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, false, origpath_index);
}


// Compare original path, mixing files and directories
int FileList::ascendingOrigpathMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, true, true, origpath_index);
}


// Compare original path, mixing files and directories, case insensitive
int FileList::ascendingOrigpathCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, true, true, origpath_index);
}


// Compare original path, natural sorting
int FileList::ascendingOrigpathNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, false, origpath_index);
}


// Compare original path, case insensitive, natural sorting
int FileList::ascendingOrigpathCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, false, origpath_index);
}


// Compare original path, mixing files and directories, natural sorting
int FileList::ascendingOrigpathMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, true, true, origpath_index);
}


// Compare original path, mixing files and directories, case insensitive, natural sorting
int FileList::ascendingOrigpathCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, true, true, origpath_index);
}


// Reversed compare file name, case insensitive
int FileList::descendingCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, false, name_index);
}


// Reversed compare file name, case insensitive, mixing files and directories
int FileList::descendingCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, true, name_index);
}


// Reversed compare file name
int FileList::descending(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, name_index);
}


// Reversed compare file name, mixing files and directories
int FileList::descendingMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, name_index);
}


// Reversed compare directory names, case insensitive
int FileList::descendingDirCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, false, dirname_index);
}


// Reversed compare directory names, case insensitive, mixing files and directories
int FileList::descendingDirCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, true, dirname_index);
}


// Reversed compare directory names
int FileList::descendingDir(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, dirname_index);
}


// Reversed compare directory names, mixing files and directories
int FileList::descendingDirMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, dirname_index);
}


// Reversed compare file name, case insensitive, natural sorting
int FileList::descendingCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, false, name_index);
}


// Reversed compare file name, case insensitive, mixing files and directories, natural sorting
int FileList::descendingCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, true, name_index);
}


// Reversed compare file name, natural sorting
int FileList::descendingNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, false, name_index);
}


// Reversed compare file name, mixing files and directories, natural sorting
int FileList::descendingMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, true, name_index);
}


// Reversed compare directory names, case insensitive, natural sorting
int FileList::descendingDirCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, false, dirname_index);
}


// Reversed compare directory names, case insensitive, mixing files and directories, natural sorting
int FileList::descendingDirCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, true, dirname_index);
}


// Reversed compare directory names, natural sorting
int FileList::descendingDirNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, false, dirname_index);
}


// Reversed compare directory names, mixing files and directories, natural sorting
int FileList::descendingDirMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, true, dirname_index);
}


// Reversed compare file type
int FileList::descendingType(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, type_index);
}


// Reversed compare file type, mixing files and directories
int FileList::descendingTypeMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, type_index);
}


// Reversed compare file extension
int FileList::descendingExt(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, ext_index);
}


// Reversed compare file extension, mixing files and directories
int FileList::descendingExtMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, ext_index);
}


// Reversed compare file size
int FileList::descendingSize(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    int sum = (int)b->isDirectory() + (int)a->isDirectory();
    if (diff)
    {
        return diff;
    }
    if (sum == 2)
    {
        if (a->itemcount != b->itemcount)
        {
            return a->itemcount > b->itemcount ? -1 : 1;
        }
        return -ascendingCase(pa, pb);
    }
    FXlong l = a->size - b->size;
    if (l)
    {
        if (l >= 0)
        {
            return -1;
        }
        else
        {
            return 1;
        }
    }
    return -ascendingCase(pa, pb);
}


// Reversed compare file size, mixing files and directories
int FileList::descendingSizeMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();
    int adir = (int)a->isDirectory();
    int bdir = (int)b->isDirectory();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    if (adir && bdir)
    {
        if (a->itemcount != b->itemcount)
        {
            return a->itemcount > b->itemcount ? -1 : 1;
        }
        return -ascendingCaseMix(pa, pb);
    }
    if (adir && !bdir)
    {
        return 1;
    }
    if (!adir && bdir)
    {
        return -1;
    }

    FXlong l = a->size - b->size;
    if (l)
    {
        if (l >= 0)
        {
            return -1;
        }
        else
        {
            return 1;
        }
    }
    return -ascendingCaseMix(pa, pb);
}


// Reversed compare file time
int FileList::descendingDate(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    if (diff)
    {
        return diff;
    }
    FXlong l = (FXlong)a->date - (FXlong)b->date;
    if (l)
    {
        return -l;
    }
    return -ascendingCase(pa, pb);
}


// Reversed compare file time, mixing files and directories
int FileList::descendingDateMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    FXlong l = (FXlong)a->date - (FXlong)b->date;
    if (l)
    {
        return -l;
    }
    return -ascendingCaseMix(pa, pb);
}


// Reversed compare file user
int FileList::descendingUser(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, user_index);
}


// Reversed compare file user, mixing files and directories
int FileList::descendingUserMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, user_index);
}


// Reversed compare file group
int FileList::descendingGroup(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, group_index);
}


// Reversed compare file group, mixing files and directories
int FileList::descendingGroupMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, group_index);
}


// Reversed compare file permission
int FileList::descendingPerms(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, perms_index);
}

// Reversed compare file permission, mixing files and directories
int FileList::descendingPermsMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, perms_index);
}


// Reversed compare link
int FileList::descendingLink(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, link_index);
}


// Reversed compare link, case insensitive
int FileList::descendingLinkCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, false, link_index);
}


// Reversed compare link, mixing files and directories
int FileList::descendingLinkMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, link_index);
}


// Reversed compare link, natural sorting
int FileList::descendingLinkNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, false, link_index);
}


// Reversed compare link, case insensitive, natural sorting
int FileList::descendingLinkCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, false, link_index);
}


// Reversed compare link, mixing files and directories, natural sorting
int FileList::descendingLinkMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, true, link_index);
}


// Reversed compare link, mixing files and directories, case insensitive, natural sorting
int FileList::descendingLinkCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, true, link_index);
}


// Reversed compare link, mixing files and directories, case insensitive
int FileList::descendingLinkCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, true, link_index);
}


// Reversed compare file deletion time
int FileList::descendingDeldate(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    int diff = (int)b->isDirectory() - (int)a->isDirectory();
    if (diff)
    {
        return diff;
    }
    FXlong l = (FXlong)a->deldate - (FXlong)b->deldate;
    if (l)
    {
        return -l;
    }
    return -ascendingCase(pa, pb);
}


// Reversed compare file deletion time, mixing files and directories
int FileList::descendingDeldateMix(const IconItem* pa, const IconItem* pb)
{
    const FileItem* a = (FileItem*)pa;
    const FileItem* b = (FileItem*)pb;

    const FXuchar* p = (const FXuchar*)a->label.text();
    const FXuchar* q = (const FXuchar*)b->label.text();

    // Directory '..' should always be on top
    if ((p[0] == '.') && (p[1] == '.') && (p[2] == '\t'))
    {
        return -1;
    }
    if ((q[0] == '.') && (q[1] == '.') && (q[2] == '\t'))
    {
        return 1;
    }

    FXlong l = (FXlong)a->deldate - (FXlong)b->deldate;
    if (l)
    {
        return -l;
    }
    return -ascendingCaseMix(pa, pb);
}


// Reversed compare original path
int FileList::descendingOrigpath(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, false, origpath_index);
}


// Reversed original path, mixing files and directories
int FileList::descendingOrigpathMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, false, false, true, origpath_index);
}


// Reversed compare original path, case insensitive
int FileList::descendingOrigpathCase(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, false, origpath_index);
}


// Reversed compare original path, mixing files and directories, case insensitive
int FileList::descendingOrigpathCaseMix(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, false, true, false, true, origpath_index);
}


// Reversed compare original path, natural sorting
int FileList::descendingOrigpathNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, false, origpath_index);
}


// Reversed original path, mixing files and directories, natural sorting
int FileList::descendingOrigpathMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, false, false, true, origpath_index);
}


// Reversed compare original path, case insensitive, natural sorting
int FileList::descendingOrigpathCaseNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, false, origpath_index);
}


// Reversed compare original path, mixing files and directories, case insensitive, natural sorting
int FileList::descendingOrigpathCaseMixNatural(const IconItem* pa, const IconItem* pb)
{
    return compare(pa, pb, true, true, false, true, origpath_index);
}


// Force an immediate update of the list
long FileList::onCmdRefresh(FXObject*, FXSelector, void*)
{
    // Force a refresh of the file association table
    if (associations)
    {
        delete associations;
        associations = new FileDict(getApp());
    }
    allowrefresh = true;
    scan(true);
    return 1;
}


// Allow or forbid file list refresh
void FileList::setAllowRefresh(const FXbool allow)
{
    if (allow == false)
    {
        allowrefresh = false;
    }
    else
    {
        allowrefresh = true;
    }
}


// Refresh; don't update if user is interacting with the list
long FileList::onCmdRefreshTimer(FXObject*, FXSelector, void*)
{
    // Don't refresh if window is minimized
    if (((FXTopWindow*)focuswindow)->isMinimized())
    {
        return 0;
    }

    // Don't refresh if not allowed
    if (flags & FLAG_UPDATE && allowrefresh)
    {
        scan(false);
        counter = (counter + 1) % REFRESH_FREQUENCY;
    }

    // Restart timer
    getApp()->addTimeout(this, ID_REFRESH_TIMER, REFRESH_INTERVAL);
    return 0;
}


// Match the comparator to the preference while preserving direction, case and grouping.
bool FileList::applyNaturalSort()
{
    static const IconListSortFunc variants[][2] =
    {
        {ascending, ascendingNatural},
        {ascendingMix, ascendingMixNatural},
        {ascendingCase, ascendingCaseNatural},
        {ascendingCaseMix, ascendingCaseMixNatural},
        {descending, descendingNatural},
        {descendingMix, descendingMixNatural},
        {descendingCase, descendingCaseNatural},
        {descendingCaseMix, descendingCaseMixNatural},
        {ascendingLink, ascendingLinkNatural},
        {ascendingLinkMix, ascendingLinkMixNatural},
        {ascendingLinkCase, ascendingLinkCaseNatural},
        {ascendingLinkCaseMix, ascendingLinkCaseMixNatural},
        {descendingLink, descendingLinkNatural},
        {descendingLinkMix, descendingLinkMixNatural},
        {descendingLinkCase, descendingLinkCaseNatural},
        {descendingLinkCaseMix, descendingLinkCaseMixNatural},
        {ascendingDir, ascendingDirNatural},
        {ascendingDirMix, ascendingDirMixNatural},
        {ascendingDirCase, ascendingDirCaseNatural},
        {ascendingDirCaseMix, ascendingDirCaseMixNatural},
        {descendingDir, descendingDirNatural},
        {descendingDirMix, descendingDirMixNatural},
        {descendingDirCase, descendingDirCaseNatural},
        {descendingDirCaseMix, descendingDirCaseMixNatural},
        {ascendingOrigpath, ascendingOrigpathNatural},
        {ascendingOrigpathMix, ascendingOrigpathMixNatural},
        {ascendingOrigpathCase, ascendingOrigpathCaseNatural},
        {ascendingOrigpathCaseMix, ascendingOrigpathCaseMixNatural},
        {descendingOrigpath, descendingOrigpathNatural},
        {descendingOrigpathMix, descendingOrigpathMixNatural},
        {descendingOrigpathCase, descendingOrigpathCaseNatural},
        {descendingOrigpathCaseMix, descendingOrigpathCaseMixNatural},
    };

    for (const auto& pair : variants)
    {
        if (sortfunc == pair[0] || sortfunc == pair[1])
        {
            sortfunc = pair[naturalsort ? 1 : 0];
            return true;
        }
    }
    return false;
}


void FileList::setNaturalSort(const FXbool natsort)
{
    naturalsort = natsort;
    applyNaturalSort();
}


// Set current filename
void FileList::setCurrentFile(const FXString& pathname)
{
    // FIXME notify argument?
    if (!pathname.empty())
    {
        setDirectory(FXPath::directory(pathname));
        setCurrentItem(findItem(FXPath::name(pathname)));
    }
}


// Get pathname to current file, if any
FXString FileList::getCurrentFile() const
{
    if (current < 0)
    {
        return FXString::null;
    }
    return getItemPathname(current);
}


// Set directory being displayed and update the history if necessary
void FileList::setDirectory(const FXString& pathname, const FXbool histupdate, FXString prevpath)
{
    // Only update the history if it was requested
    if (histupdate)
    {
        // At first call, allocate the history
        if (forwardhist == NULL)
        {
            forwardhist = new StringList();
        }
        if (backhist == NULL)
        {
            backhist = new StringList();
        }
        // Update the history
        else
        {
            backhist->insertFirstItem(getDirectory());
            forwardhist->removeAllItems();
        }
    }

    FXString path("");

    // FIXME notify argument?
    if (!pathname.empty())
    {
        path = FXPath::absolute(directory, pathname);

        while (!FXPath::isTopDirectory(path) && !xf_isdirectory(path))
        {
            path = FXPath::upLevel(path);
        }
        if (directory != path)
        {
            directory = xf_cleanpath(path);
            expandedfolders.clear();
            folderdates.clear();
            hiddenfiledates.clear();
            clearItems();
            list = NULL;
            scan(true);
        }
    }
    // If possible, select directory we came from, otherwise select first item
    if (hasFocus())
    {
        int sel_index = 0;

        if (!prevpath.empty())
        {
            if (path == FXPath::upLevel(prevpath)) // Did we come from subdirectory?
            {
                // Find dir in list
                sel_index = findItem(FXPath::name(prevpath));
                if ((sel_index == -1) && getNumItems())
                {
                    // Not found, select first item
                    sel_index = 0;
                }
            }
        }

        if ((sel_index != -1) && getNumItems())
        {
            enableItem(sel_index);
            setCurrentItem(sel_index);
        }
    }

    // Autosize name column in detailed mode
    IconList::autosizeNameHeader();
}


// Set the pattern to filter
void FileList::setPattern(const FXString& ptrn)
{
    if (ptrn.empty())
    {
        return;
    }
    if (pattern != ptrn)
    {
        pattern = ptrn;
        scan(true);
    }
    setFocus();
}


// Change file match mode
void FileList::setMatchMode(FXuint mode)
{
    if (matchmode != mode)
    {
        matchmode = mode;
        scan(true);
    }
    setFocus();
}


// Return true if showing hidden files
FXbool FileList::shownHiddenFiles() const
{
    return (options & FILELIST_SHOWHIDDEN) != 0;
}


// Change show hidden files mode
void FileList::showHiddenFiles(FXbool shown)
{
    FXuint opts = shown ? (options | FILELIST_SHOWHIDDEN) : (options & ~FILELIST_SHOWHIDDEN);

    if (opts != options)
    {
        for (FXint index = 0; index < items.no(); ++index)
        {
            static_cast<FileItem*>(items[index])->itemcount = -1;
        }
        options = opts;
        scan(true);
    }
    setFocus();
}


void FileList::beginThumbnailListing()
{
    if (displaythumbnails && associations && !thumbnailLoader)
    {
        std::unique_ptr<ThumbnailLoader> loader(new ThumbnailLoader(getApp()));
        if (loader->start())
        {
            thumbnailLoader = loader.release();
        }
    }
    if (thumbnailLoader)
    {
        bigThumbnailSize = (FXint)FXCLAMP(1.0, scalefrac * getZoom() *
            getApp()->reg().readUnsignedEntry("SETTINGS", "bigthumb_size", 32), (double)INT_MAX);
        miniThumbnailSize = (FXint)FXCLAMP(1.0, scalefrac * getZoom() *
            getApp()->reg().readUnsignedEntry("SETTINGS", "minithumb_size", 16), (double)INT_MAX);
        thumbnailLoader->beginListing();
    }
}


FXulong FileList::requestThumbnail(const FXString& path, const struct stat& info)
{
    if (!displaythumbnails || !associations || !thumbnailLoader || !S_ISREG(info.st_mode) ||
        !thumbnailExtension(path))
    {
        return 0;
    }
    return thumbnailLoader->request(path, info, bigThumbnailSize, miniThumbnailSize);
}


bool FileList::installThumbnail(FileItem* item, const FXString& path)
{
    if (!displaythumbnails || !item->thumbnailVersion)
    {
        return false;
    }
    const ThumbnailLoader::Images* images = thumbnailLoader->lookup(path, item->thumbnailVersion);
    if (!images || !images->big)
    {
        return false;
    }

    auto big = ThumbnailLoader::cloneIcon(getApp(), *images->big);
    auto mini = ThumbnailLoader::cloneIcon(getApp(), *images->mini);
    item->setBigIcon(big.release(), true, item->isSymlink() ? biglinkbadgeicon : NULL);
    item->setMiniIcon(mini.release(), true, item->isSymlink() ? minilinkbadgeicon : NULL);
    return true;
}


void FileList::submitThumbnailListing()
{
    if (thumbnailLoader && thumbnailLoader->submitListing() &&
        !getApp()->hasTimeout(this, ID_THUMBNAILS_READY))
    {
        getApp()->addTimeout(this, ID_THUMBNAILS_READY, 40);
    }
}


long FileList::onThumbnailsReady(FXObject*, FXSelector, void*)
{
    std::deque<ThumbnailLoader::Result> results;
    const bool more = thumbnailLoader->takeResults(results);
    std::set<FXulong> completed;
    for (auto& result : results)
    {
        completed.insert(result.job.version);
        thumbnailLoader->remember(std::move(result));
    }

    bool changed = false;
    if (displaythumbnails && !completed.empty())
    {
        for (FXint index = 0; index < items.no(); ++index)
        {
            auto* item = static_cast<FileItem*>(items[index]);
            if (completed.count(item->thumbnailVersion) && installThumbnail(item, getItemPathname(index)))
            {
                if (id())
                {
                    item->create();
                }
                changed = true;
            }
        }
    }
    thumbnailLoader->trim();
    if (changed)
    {
        recalc();
        update();
    }
    if (more)
    {
        getApp()->addTimeout(this, ID_THUMBNAILS_READY, 40);
    }
    return 1;
}


// Return true if showing thumbnails
FXbool FileList::shownThumbnails() const
{
    return displaythumbnails;
}


// Change show thumbnails mode
void FileList::showThumbnails(FXbool display)
{
    displaythumbnails = display;

    // Refresh to display or hide thumbnails
    scan(true);
    setFocus();
}


// Return true if showing directories only
FXbool FileList::showOnlyDirectories() const
{
    return (options & FILELIST_SHOWDIRS) != 0;
}


// Change show directories only mode
void FileList::showOnlyDirectories(FXbool shown)
{
    FXuint opts = shown ? (options | FILELIST_SHOWDIRS) : (options & ~FILELIST_SHOWDIRS);

    if (opts != options)
    {
        options = opts;
        scan(true);
    }
    setFocus();
}


void FileList::readHiddenNames(const FXString& directory, std::set<FXString>& names)
{
    FXString pathname = FXPath::absolute(directory, ".hidden");
    hiddenfiledates[pathname] = xf_read_hidden_names(pathname, names);
}


bool FileList::showsFolderCounts()
{
    return !(options & (ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS)) && getHeaderIndex(ID_COL_SIZE) >= 0;
}


static FXString folderCountLabel(FXlong count)
{
    FXString label;
    if (count >= 0)
    {
        label.format(count == 1 ? _("%s item") : _("%s items"), FXStringVal(count).text());
    }
    return label;
}


void FileList::submitFolderCounts(bool refresh)
{
    std::set<FXString> paths;
    if (showsFolderCounts())
    {
        for (FXint index = 0; index < items.no(); ++index)
        {
            if (isItemDirectory(index) && getItemFilename(index) != "..")
            {
                paths.insert(getItemPathname(index));
            }
        }
    }
    if (!paths.empty() && !folderCounter)
    {
        std::unique_ptr<FolderCounter> worker(new FolderCounter);
        if (worker->start())
        {
            folderCounter = worker.release();
        }
    }
    if (folderCounter && folderCounter->submit(directory, shownHiddenFiles(), std::move(paths), refresh) &&
        !getApp()->hasTimeout(this, ID_FOLDER_COUNTS_READY))
    {
        getApp()->addTimeout(this, ID_FOLDER_COUNTS_READY, 100);
    }
}


long FileList::onFolderCountsReady(FXObject*, FXSelector, void*)
{
    if (isEditingName() || !(flags & FLAG_UPDATE) || !allowrefresh)
    {
        getApp()->addTimeout(this, ID_FOLDER_COUNTS_READY, 100);
        return 1;
    }

    FolderCounter::Counts results;
    if (folderCounter->takeResults(results))
    {
        getApp()->addTimeout(this, ID_FOLDER_COUNTS_READY, 100);
    }
    if (results.empty() || !showsFolderCounts())
    {
        return 1;
    }

    const FXint sizeColumn = getHeaderIndex(ID_COL_SIZE);
    bool changed = false;
    for (FXint index = 0; index < items.no(); ++index)
    {
        if (!isItemDirectory(index))
        {
            continue;
        }
        auto* item = static_cast<FileItem*>(items[index]);
        const auto result = results.find(getItemPathname(index));
        if (result == results.end() || item->itemcount == result->second)
        {
            continue;
        }

        FXint start = 0;
        for (FXint column = 0; column < sizeColumn; ++column)
        {
            start = item->label.find('\t', start) + 1;
        }
        const FXint end = item->label.find('\t', start);
        item->itemcount = result->second;
        item->label.replace(start, end - start, folderCountLabel(item->itemcount));
        changed = true;
    }

    if (changed)
    {
        if (sortfunc == ascendingSize || sortfunc == descendingSize ||
            sortfunc == ascendingSizeMix || sortfunc == descendingSizeMix)
        {
            sortItems();
        }
        recalc();
        update();
    }
    return 1;
}


// Create custom item
IconItem* FileList::createItem(const FXString& text, FXIcon* big, FXIcon* mini, void* ptr)
{
    return new FileItem(getApp(), text, big, mini, ptr);
}


// Is directory
FXbool FileList::isItemDirectory(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::isItemDirectory: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return (((FileItem*)items[index])->state & FileItem::FOLDER) != 0;
}


// Is file
FXbool FileList::isItemFile(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::isItemFile: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return (((FileItem*)items[index])->state &
            (FileItem::FOLDER | FileItem::CHARDEV | FileItem::BLOCKDEV | FileItem::FIFO | FileItem::SOCK)) == 0;
}


// Is executable
FXbool FileList::isItemExecutable(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::isItemExecutable: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return (((FileItem*)items[index])->state & FileItem::EXECUTABLE) != 0;
}


// Is link
FXbool FileList::isItemLink(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::isItemLink: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return (((FileItem*)items[index])->state & FileItem::SYMLINK) != 0;
}


// Get file name from item at index
FXString FileList::getItemFilename(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::getItemFilename: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    FXString label = items[index]->getText();
    return label.section('\t', 0);
}


// Get pathname from item at index, relatively to the current directory
FXString FileList::getItemPathname(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::getItemPathname: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    const FileItem* item = (const FileItem*)items[index];
    if (!item->pathname.empty())
    {
        return item->pathname;
    }
    FXString label = items[index]->getText();
    return FXPath::absolute(directory, label.section('\t', 0));
}


// Get full pathname from item at index, as obtained from the label string
FXString FileList::getItemFullPathname(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::getItemFullPathname: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    FXString label = items[index]->getText();
    return label.rafter('\t');
}


// Get associations (if any) from the file
FileAssoc* FileList::getItemAssoc(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::getItemAssoc: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return ((FileItem*)items[index])->assoc;
}


// Return file size of the item
FXulong FileList::getItemFileSize(int index) const
{
    if ((FXuint)index >= (FXuint)items.no())
    {
        fprintf(stderr, "%s::getItemFileSize: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }
    return ((FileItem*)items[index])->size;
}


// Change associations table; force a rescan so as to
// update the bindings in each item to the new associations
void FileList::setAssociations(FileDict* assocs)
{
    if (associations != assocs)
    {
        associations = assocs;
        scan(true);
    }
    setFocus();
}


// Change header size
void FileList::setHeaderSize(FXuint index, FXuint size)
{
    if (getHeaderId(index) == ID_COL_ORIGPATH)
    {
        origpath_size = size;
    }
    else if (getHeaderId(index) == ID_COL_DELDATE)
    {
        deldate_size = size;
    }
    else
    {
        if ((FXuint)index >= (FXuint)header->getNumItems())
        {
            fprintf(stderr, "%s::setHeaderSize: index out of range.\n", getClassName());
            exit(EXIT_FAILURE);
        }
        else
        {
            header->setItemSize(index, size);
        }
    }
}


// Get header size
int FileList::getHeaderSize(FXuint index)
{
    if (getHeaderId(index) == ID_COL_ORIGPATH)
    {
        return origpath_size;
    }

    if (getHeaderId(index) == ID_COL_DELDATE)
    {
        return deldate_size;
    }

    if ((FXuint)index >= (FXuint)header->getNumItems())
    {
        fprintf(stderr, "%s::getHeaderSize: index out of range.\n", getClassName());
        exit(EXIT_FAILURE);
    }

    return header->getItemSize(index);
}


// Update refresh timer if the window is unminimized
long FileList::onUpdRefreshTimer(FXObject*, FXSelector, void*)
{
    static FXbool prevMinimized = true;
    static FXbool minimized = true;

    prevMinimized = minimized;
    if (((FXTopWindow*)focuswindow)->isMinimized())
    {
        minimized = false;
    }
    else
    {
        minimized = true;
    }

    // Update refresh timer
    if ((prevMinimized == false) && (minimized == true))
    {
        onCmdRefreshTimer(0, 0, 0);
    }

    return 1;
}


// A selected directory already includes its selected descendants in file operations.
void FileList::deselectDescendants()
{
    for (int i = 0; i < items.no(); i++)
    {
        if (isItemSelected(i))
        {
            for (FileItem* parent = ((FileItem*)items[i])->parent; parent; parent = parent->parent)
            {
                if (parent->isSelected())
                {
                    deselectItem(i, true);
                    break;
                }
            }
        }
    }
}


// Expand or collapse without changing the panel's current directory.
void FileList::toggleFolder(int index)
{
    if (!expandablefolders || (options & (ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS)) ||
        index < 0 || index >= items.no())
    {
        return;
    }
    FileItem* item = (FileItem*)items[index];
    if (!item->expandable)
    {
        return;
    }
    FXString path = getItemPathname(index);
    if (expandedfolders.count(path))
    {
        FXString prefix = path + PATHSEPSTRING;
        for (std::set<FXString>::iterator it = expandedfolders.begin(); it != expandedfolders.end(); )
        {
            if (*it == path || it->left(prefix.length()) == prefix)
            {
                expandedfolders.erase(it++);
            }
            else
            {
                ++it;
            }
        }
        // A disappearing current row must not leave focus on an unrelated file.
        if (current >= 0 && getItemPathname(current).left(prefix.length()) == prefix)
        {
            setCurrentItem(index, true);
        }
    }
    else
    {
        DIR* dirp = opendir(path.text());
        if (!dirp)
        {
            MessageBox::error(this, BOX_OK, _("Error"), _("Can't enter folder %s: %s"),
                              path.text(), strerror(errno));
            return;
        }
        closedir(dirp);
        expandedfolders.insert(path);
    }
    scan(true);
    anchor = extent = current;
    autosizeNameHeader();
}


// Disclosure arrows consume the click so single-click opening is unaffected.
long FileList::onExpandPress(FXObject* sender, FXSelector sel, void* ptr)
{
    FXEvent* event = (FXEvent*)ptr;
    disclosurepress = false;
    if (isEnabled() && expandablefolders && !(options & (ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS)))
    {
        if (flags & FLAG_RECALC)
        {
            recompute();
        }
        int index = getItemAt(event->win_x, event->win_y, event->state);
        if (index >= 0 && event->win_y >= pos_y + header->getDefaultHeight())
        {
            FileItem* item = (FileItem*)items[index];
            int x = pos_x + 2 + item->getTreeOffset() - 18;
            if (item->expandable && event->win_x >= x && event->win_x < x + 18 &&
                event->win_x < pos_x + header->getItemSize(0))
            {
                handle(this, FXSEL(SEL_FOCUS_SELF, 0), ptr);
                disclosurepress = true;
                grab();
                toggleFolder(index);
                return 1;
            }
        }
    }
    return IconList::onLeftBtnPress(sender, sel, ptr);
}


long FileList::onExpandRelease(FXObject* sender, FXSelector sel, void* ptr)
{
    if (disclosurepress)
    {
        disclosurepress = false;
        ungrab();
        return 1;
    }
    return IconList::onLeftBtnRelease(sender, sel, ptr);
}


static IconList::ZoomAction fileListZoomAction(FXSelector sel)
{
    switch (FXSELID(sel))
    {
    case FileList::ID_ZOOM_OUT: return IconList::ZoomAction::Out;
    case FileList::ID_ZOOM_IN: return IconList::ZoomAction::In;
    default: return IconList::ZoomAction::Reset;
    }
}


long FileList::onCmdZoom(FXObject*, FXSelector sel, void*)
{
    changeZoom(fileListZoomAction(sel));
    setFocus();
    return 1;
}


long FileList::onUpdZoom(FXObject* sender, FXSelector sel, void*)
{
    const bool enabled = canZoom(fileListZoomAction(sel));
    sender->handle(this, FXSEL(SEL_COMMAND, enabled ? FXWindow::ID_ENABLE : FXWindow::ID_DISABLE), NULL);
    return 1;
}


// Only detailed lists display descendants.
long FileList::onCmdView(FXObject*, FXSelector sel, void*)
{
    FXuint style = getListStyle() & ~(ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS);
    if (FXSELID(sel) == ID_SHOW_BIG_ICONS)
    {
        style |= ICONLIST_BIG_ICONS;
    }
    else if (FXSELID(sel) == ID_SHOW_MINI_ICONS)
    {
        style |= ICONLIST_MINI_ICONS;
    }
    setListStyle(style);
    // Keep list shortcuts available after a view button takes focus.
    setFocus();
    return 1;
}


void FileList::setListStyle(FXuint style)
{
    FXuint oldstyle = getListStyle();
    IconList::setListStyle(style);
    if ((oldstyle ^ style) & (ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS))
    {
        scan(true);
    }
}


void FileList::setZoom(double value)
{
    const double previous = getZoom();
    IconList::setZoom(value);
    if (getZoom() != previous && shownThumbnails())
    {
        scan(true);
    }
}


// Scan items to see if listing is necessary
void FileList::scan(FXbool force)
{
    // Keep the item and selection stable until inline editing finishes.
    if (isEditingName())
    {
        return;
    }
    FXbool expand = !(options & FILELIST_SEARCH) &&
                    getApp()->reg().readUnsignedEntry("SETTINGS", "expandable_folders", true);
    if (expand != expandablefolders)
    {
        expandablefolders = expand;
        if (!expand)
        {
            expandedfolders.clear();
        }
        force = true;
    }
    // Watch directories whose contents are displayed.
    for (std::map<FXString, FXTime>::const_iterator it = folderdates.begin(); it != folderdates.end(); ++it)
    {
        struct stat info;
        if (!xf_info(it->first, info) || it->second != xf_stat_time(info))
        {
            force = true;
            break;
        }
    }
    if (!(options & FILELIST_SHOWHIDDEN))
    {
        for (std::map<FXString, FXTime>::const_iterator it = hiddenfiledates.begin(); it != hiddenfiledates.end(); ++it)
        {
            struct stat info;
            FXTime date = xf_stat(it->first.text(), &info) == 0 ? xf_stat_time(info) : 0;
            if (date != it->second)
            {
                force = true;
                break;
            }
        }
    }
    // Start wait cursor if refresh forced (use custom function)
    if (force)
    {
        xf_setwaitcursor(getApp(), BEGIN_CURSOR);
    }

    // Special case where the file list is a search list
    if (options & FILELIST_SEARCH)
    {
        FXbool updated = updateItems(force);
        if (updated)
        {
            sortItems(); // Only sort if search list was updated
        }
    }
    // Normal case
    else
    {
        struct stat info;

        // Stat the current directory
        if (xf_info(directory, info))
        {
            // New date of directory
            FXTime newdate = (FXTime)FXMAX(info.st_mtime, info.st_ctime);

            // Forced, directory date was changed, or failed to get proper date or counter expired
            if (force || (timestamp != newdate) || (counter == 0))
            {
                // And do the refresh
#if defined(linux)
                refreshMtdevices();
#endif
                listItems(force);
                sortItems();

                // Remember when we did this
                timestamp = newdate;
            }
        }
        // Move to higher directory
        else
        {
            setDirectory(FXPath::upLevel(directory));
        }
    }

    // Stop wait cursor if refresh forced (use custom function)
    if (force)
    {
        xf_setwaitcursor(getApp(), END_CURSOR);
    }
}


// Set labels for file and search lists
void FileList::setItemLabels(FXuint* idCol, FXuint* idColTrash, FXbool inTrash, FXString filename, FXString dirname,
                             FXString hsize, FXString filetype, FXString ext, FXString mod, FXString usrid,
                             FXString grpid, FXString perms, FXString linkpath, FXString origpath, FXString del,
                             FXString pathname, FXString* labels)
{
    // In Trash
    if (!(options & FILELIST_SEARCH) && inTrash)
    {
        for (FXuint i = 0; i < nbColsTrash; i++)
        {
            switch (idColTrash[i])
            {
            case ID_COL_NAME:
                labels[i] = filename;
                break;

            case ID_COL_ORIGPATH:
                labels[i] = origpath;
                break;

            case ID_COL_SIZE:
                labels[i] = hsize;
                break;

            case ID_COL_TYPE:
                labels[i] = filetype;
                break;

            case ID_COL_EXT:
                labels[i] = ext;
                break;

            case ID_COL_DATE:
                labels[i] = mod;
                break;

            case ID_COL_DELDATE:
                labels[i] = del;
                break;

            case ID_COL_USER:
                labels[i] = usrid;
                break;

            case ID_COL_GROUP:
                labels[i] = grpid;
                break;

            case ID_COL_PERMS:
                labels[i] = perms;
                break;

            case ID_COL_LINK:
                if (linkpath.length() != 0)
                {
                    labels[i] = "-> " + linkpath;
                }
                else
                {
                    labels[i] = linkpath;                    
                }
                break;
            }
        }

        // Pathname is always at last position
        labels[NMAX_COLS + 2] = pathname;
    }
    // Not in Trash
    else
    {
        for (FXuint i = 0; i < nbCols; i++)
        {
            switch (idCol[i])
            {
            case ID_COL_NAME:
                labels[i] = filename;
                break;

            case ID_COL_DIRNAME:
                labels[i] = dirname;
                break;

            case ID_COL_SIZE:
                labels[i] = hsize;
                break;

            case ID_COL_TYPE:
                labels[i] = filetype;
                break;

            case ID_COL_EXT:
                labels[i] = ext;
                break;

            case ID_COL_DATE:
                labels[i] = mod;
                break;

            case ID_COL_USER:
                labels[i] = usrid;
                break;

            case ID_COL_GROUP:
                labels[i] = grpid;
                break;

            case ID_COL_PERMS:
                labels[i] = perms;
                break;

            case ID_COL_LINK:
                if (linkpath.length() != 0)
                {
                    labels[i] = "-> " + linkpath;
                }
                else
                {
                    labels[i] = linkpath;                    
                }
                break;
            }
        }

        // Pathname is always at last position
        labels[NMAX_COLS + 2] = pathname;
    }
}


// Update the list (used in a search list)
FXbool FileList::updateItems(FXbool force)
{
    FXString grpid, usrid, perms, linkpath, mod, ext, del;
    FXString filename, dirname, pathname;
    FileItem* item;
    FileAssoc* fileassoc;
    FXString filetype, lowext;
    FXIcon* big, * mini;
    time_t filemtime, filectime;
    struct stat info, linfo;
    FXbool isLink, isBrokenLink, isLinkToDir;
    FXbool updated = false;

    beginThumbnailListing();
    // Loop over the item list
    for (int u = 0; u < getNumItems(); u++)
    {
        // Current item
        item = (FileItem*)getItem(u);
        pathname = getItemFullPathname(u);
        item->pathname = pathname;
        dirname = FXPath::directory(pathname);
        filename = FXPath::name(pathname);

        // Get file/link info and indicate if it is a link
        if (xf_lstat(pathname.text(), &linfo) != 0)
        {
            removeItem(u, true);
            u--;
            continue;
        }
        isLink = S_ISLNK(linfo.st_mode);

        // Find if it is a broken link or a link to a directory
        isBrokenLink = false;
        isLinkToDir = false;
        if (isLink)
        {
            if (xf_stat(pathname.text(), &info) != 0)
            {
                isBrokenLink = true;
            }
            else if (S_ISDIR(info.st_mode))
            {
                isLinkToDir = true;
            }

            linkpath = xf_cleanpath(xf_readlink(pathname));
        }
        else
        {
            linkpath = "";
        }

        // If not a directory, nor a link to a directory and we want only directories, skip it
        if (!isLinkToDir && !S_ISDIR(linfo.st_mode) && (options & FILELIST_SHOWDIRS))
        {
            continue;
        }

        // File times
        filemtime = linfo.st_mtime;
        filectime = linfo.st_ctime;

        const FXulong thumbnailVersion = isBrokenLink ? 0 :
            requestThumbnail(pathname, isLink ? info : linfo);

        // Update only if the item has changed (mtime or ctime)
        if (force || item->thumbnailVersion != thumbnailVersion || (item->date != filemtime) ||
            (item->cdate != filectime))
        {
            // Indicate that the list was updated
            updated = true;

            // Obtain user name
            usrid = FXSystem::userName(linfo.st_uid);

            // Obtain group name
            grpid = FXSystem::groupName(linfo.st_gid);

            // Permissions (caution : we don't use the FXSystem::modeString() function because
            // it seems to be incompatible with the info.st_mode format)
            perms = xf_permissions(linfo.st_mode);

            // Mod time
            mod = FXSystem::time("%x %X", filemtime);

            del = "";
            ext = "";
            // Obtain the extension for files only
            if (!S_ISDIR(linfo.st_mode))
            {
                ext = FXPath::name(pathname).rafter('.', 2).lower();
                if ((ext == "tar.gz") || (ext == "tar.bz2") || (ext == "tar.xz") || (ext == "tar.zst") ||
                    (ext == "tar.z")) // Special cases
                {
                    // Do nothing
                }
                else
                {
                    ext = FXPath::extension(pathname).lower();
                }
            }

            // Obtain the stat info on the file itself
            if (xf_stat(pathname.text(), &info) != 0)
            {
                // Except in the case of a broken link
                if (isBrokenLink)
                {
                    int ret = xf_lstat(pathname.text(), &info);
                    if (ret < 0)  // Should not happen
                    {
                        fprintf(stderr, "%s", strerror(errno));
                    }
                }
                else
                {
                    removeItem(u, true);
                    u--;
                    continue;
                }
            }

            // Set item flags from the obtained info
            if (S_ISDIR(info.st_mode))
            {
                item->state |= FileItem::FOLDER;
            }
            else
            {
                item->state &= ~FileItem::FOLDER;
            }
            if (S_ISLNK(info.st_mode))
            {
                item->state |= FileItem::SYMLINK;
            }
            else
            {
                item->state &= ~FileItem::SYMLINK;
            }
            if (S_ISCHR(info.st_mode))
            {
                item->state |= FileItem::CHARDEV;
            }
            else
            {
                item->state &= ~FileItem::CHARDEV;
            }
            if (S_ISBLK(info.st_mode))
            {
                item->state |= FileItem::BLOCKDEV;
            }
            else
            {
                item->state &= ~FileItem::BLOCKDEV;
            }
            if (S_ISFIFO(info.st_mode))
            {
                item->state |= FileItem::FIFO;
            }
            else
            {
                item->state &= ~FileItem::FIFO;
            }
            if (S_ISSOCK(info.st_mode))
            {
                item->state |= FileItem::SOCK;
            }
            else
            {
                item->state &= ~FileItem::SOCK;
            }
            if ((info.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) && !(S_ISDIR(info.st_mode) || S_ISCHR(info.st_mode) ||
                                                                    S_ISBLK(info.st_mode) || S_ISFIFO(info.st_mode) ||
                                                                    S_ISSOCK(info.st_mode)))
            {
                item->state |= FileItem::EXECUTABLE;
            }
            else
            {
                item->state &= ~FileItem::EXECUTABLE;
            }

            // We can drag items
            item->state |= FileItem::DRAGGABLE;

            // Assume no associations
            fileassoc = NULL;

            // Determine icons and type
            if (item->state & FileItem::FOLDER)
            {
                if (!xf_isreadexecutable(pathname))
                {
                    big = bigfolderlockedicon;
                    mini = minifolderlockedicon;
                    filetype = _("Folder");
                }
                else
                {
                    big = bigfoldericon;
                    mini = minifoldericon;
                    filetype = _("Folder");
                }
            }
            else if (item->state & FileItem::CHARDEV)
            {
                big = bigchardevicon;
                mini = minichardevicon;
                filetype = _("Character Device");
            }
            else if (item->state & FileItem::BLOCKDEV)
            {
                big = bigblockdevicon;
                mini = miniblockdevicon;
                filetype = _("Block Device");
            }
            else if (item->state & FileItem::FIFO)
            {
                big = bigpipeicon;
                mini = minipipeicon;
                filetype = _("Named Pipe");
            }
            else if (item->state & FileItem::SOCK)
            {
                big = bigsocketicon;
                mini = minisocketicon;
                filetype = _("Socket");
            }
            else if (item->state & FileItem::EXECUTABLE)
            {
                big = bigexecicon;
                mini = miniexecicon;
                filetype = _("Executable");
                if (associations)
                {
                    fileassoc = associations->findFileBinding(pathname.text());
                }
            }
            else
            {
                big = bigdocicon;
                mini = minidocicon;
                filetype = _("Document");
                if (associations)
                {
                    fileassoc = associations->findFileBinding(pathname.text());
                }
            }

            // If association is found, use it
            if (fileassoc)
            {
                // Don't use associations when the file name is also an extension name (ex: zip, rar, tar, etc.)
                // and is not executable
                if (!(FXPath::name(pathname) == fileassoc->key) || !(item->state & FileItem::EXECUTABLE))
                {
                    filetype = fileassoc->extension.text();

                    if (fileassoc->bigicon)
                    {
                        big = fileassoc->bigicon;
                    }
                    if (fileassoc->miniicon)
                    {
                        mini = fileassoc->miniicon;
                    }
                }
            }

            // Symbolic links have a specific type
            if (isBrokenLink)
            {
                filetype = _("Broken Link");
            }
            else if (isLink)
            {
                // Referred file is executable
                if (item->state & FileItem::EXECUTABLE)
                {
                    filetype = FXString(_("Link to ")) + _("Executable");
                }
                else
                {
                    if (associations)
                    {
                        // Don't forget to remove trailing '/' here!
                        fileassoc = associations->findFileBinding(linkpath.text());
                        if (fileassoc && (fileassoc->extension != ""))
                        {
                            filetype = _("Link to ") + fileassoc->extension;

                            if (fileassoc->bigicon)
                            {
                                big = fileassoc->bigicon;
                            }
                            if (fileassoc->miniicon)
                            {
                                mini = fileassoc->miniicon;
                            }
                        }
                        // If no association found, get the link file type from the referred file type
                        else
                        {
                            if (item->state & FileItem::FOLDER)
                            {
                                filetype = _("Folder");
                            }
                            else if (item->state & FileItem::CHARDEV)
                            {
                                filetype = _("Character Device");
                            }
                            else if (item->state & FileItem::BLOCKDEV)
                            {
                                filetype = _("Block Device");
                            }
                            else if (item->state & FileItem::FIFO)
                            {
                                filetype = _("Named Pipe");
                            }
                            else if (item->state & FileItem::SOCK)
                            {
                                filetype = _("Socket");
                            }
                            else if (item->state & FileItem::EXECUTABLE)
                            {
                                filetype = _("Executable");
                            }
                            else
                            {
                                filetype = _("Document");
                            }

                            filetype = _("Link to ") + filetype;
                        }
                    }
                }
            }

            // Directories display an item count instead of their size in bytes.
            FXString hsize;
            if (S_ISDIR(linfo.st_mode) || isLinkToDir)
            {
                hsize = folderCountLabel(item->itemcount);
            }
            else
            {
                item->itemcount = -1;
                char size[64];
#if __WORDSIZE == 64
                snprintf(size, sizeof(size), "%lu", (FXulong)linfo.st_size);
#else
                snprintf(size, sizeof(size), "%llu", (FXulong)linfo.st_size);
#endif
                hsize = xf_humansize(size);
            }

            // Set item icons
            if (isLink)
            {
                if (isBrokenLink)
                {
                    item->setBigIcon(bigbrokenlinkicon);
                    item->setMiniIcon(minibrokenlinkicon);
                }
                else
                {
                    item->setBigIcon(big, false, biglinkbadgeicon);
                    item->setMiniIcon(mini, false, minilinkbadgeicon);
                }
            }
            else
            {
                item->setBigIcon(big);
                item->setMiniIcon(mini);
            }

            item->thumbnailVersion = thumbnailVersion;
            installThumbnail(item, pathname);

            // Set other item attributes
            item->size = (FXulong)linfo.st_size;
            item->assoc = fileassoc;
            item->date = filemtime;
            item->cdate = filectime;

#if defined(linux)
            // Devices have a specific icon
            if (fsdevices->find(pathname.text()))
            {
                filetype = _("Mount Point");

                if (xf_strequal(fsdevices->find(pathname.text()), "harddrive"))
                {
                    item->setBigIcon(bigharddriveicon);
                    item->setMiniIcon(miniharddriveicon);
                }
                else if (xf_strequal(fsdevices->find(pathname.text()), "nfsdisk"))
                {
                    item->setBigIcon(bignetdriveicon);
                    item->setMiniIcon(mininetdriveicon);
                }
                else if (xf_strequal(fsdevices->find(pathname.text()), "smbdisk"))
                {
                    item->setBigIcon(bignetdriveicon);
                    item->setMiniIcon(mininetdriveicon);
                }
                else if (xf_strequal(fsdevices->find(pathname.text()), "floppy"))
                {
                    item->setBigIcon(bigfloppyicon);
                    item->setMiniIcon(minifloppyicon);
                }
                else if (xf_strequal(fsdevices->find(pathname.text()), "cdrom"))
                {
                    item->setBigIcon(bigcdromicon);
                    item->setMiniIcon(minicdromicon);
                }
                else if (xf_strequal(fsdevices->find(pathname.text()), "zip"))
                {
                    item->setBigIcon(bigzipdiskicon);
                    item->setMiniIcon(minizipdiskicon);
                }
            }
#endif

            // Update item label
            // NB : Item del is empty if we are not in trash can
            //      Item pathname is not displayed but is used in the tooltip
            if (dirname.length() > 256)
            {
                dirname = dirname.trunc(256) + "[...]"; // Truncate directory path name to 256 characters
                                                        // to prevent overflow
            }

            // Order labels
            setItemLabels(idCol, idColTrash, false, filename, dirname, hsize, filetype, ext, mod, usrid, grpid, perms,
                          linkpath, "", del, pathname, labels);

            // Set labels
            item->label.format("%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s",
                               labels[0].text(), labels[1].text(), labels[2].text(), labels[3].text(),
                               labels[4].text(), labels[5].text(), labels[6].text(), labels[7].text(),
                               labels[8].text(), labels[9].text(), labels[10].text(), labels[11].text());
        }

        // Finally don't forget to create the item!
        item->create();

    }

    // Gotta recalc size of content
    if (updated)
    {
        recalc();
    }

    submitThumbnailListing();
    submitFolderCounts(force || counter == 0);
    return updated;
}


// List directory (used in a standard file list)
void FileList::listItems(FXbool force)
{
    FileItem* oldlist, * newlist;
    FileItem** po, ** pn, ** pp;
    FXString grpid, usrid, perms, linkpath, mod, ext, del, origpath;
    FXString name, dirname, pathname;
    FileItem* curitem = NULL;
    FileItem* anchoritem = (anchor >= 0 && anchor < items.no()) ? (FileItem*)items[anchor] : NULL;
    FileItem* extentitem = (extent >= 0 && extent < items.no()) ? (FileItem*)items[extent] : NULL;
    FileItem* item, * link;
    FileAssoc* fileassoc;
    FXString filetype, lowext, timeformat;
    FXIcon* big, * mini;
    time_t filemtime, filectime;
    struct stat info, linfo;
    struct dirent* dp;
    DIR* dirp;
    FXbool isLink, isBrokenLink, isLinkToDir;
    FXlong deldate;

    FXbool tree = expandablefolders && !(options & (ICONLIST_BIG_ICONS | ICONLIST_MINI_ICONS));
    std::vector<std::pair<FXString, FileItem*> > folders;
    folders.push_back(std::make_pair(directory, (FileItem*)NULL));
    beginThumbnailListing();
    folderdates.clear();
    hiddenfiledates.clear();

    // Read time format
    timeformat = getApp()->reg().readStringEntry("SETTINGS", "time_format", DEFAULT_TIME_FORMAT);

    // Build old and new insert-order lists
    oldlist = list;
    newlist = NULL;

    // Head of old and new lists
    po = &oldlist;
    pn = &newlist;

    // Remember current item
    if (0 <= current)
    {
        curitem = (FileItem*)items[current];
    }

    // Start inserting
    current = anchor = extent = -1;
    items.clear();

    // Get info about directory
    if (xf_stat(directory.text(), &info) == 0)
    {
        // Need latest change no matter what actually changed!
        timestamp = FXMAX(info.st_mtime, info.st_ctime);

        // Set path to stat with
        dirname = directory.text();

        if (dirname != ROOTDIR)
        {
            dirname += PATHSEPSTRING;
        }

        // Add the deletion time and original path headers if we are in trash can
        if (!(options & FILELIST_SEARCH) && (dirname.left(trashfileslocation.length()) == trashfileslocation))
        {
            if (getNumHeaders() == (int)nbCols)
            {
                // Remove all headers and get their size
                FXuint size[NMAX_COLS + 2];
                for (FXuint i = 0; i < nbCols; i++)
                {
                    size[i] = header->getItemSize(0);
                    removeHeader(0);
                }

                // Append headers and set their size
                FXuint j = 0;
                for (FXuint i = 0; i < nbColsTrash; i++)
                {
                    if (idColTrash[i] == ID_COL_ORIGPATH)
                    {
                        appendHeader(getHeaderName(idColTrash[i]), NULL, (int)round(origpath_size * getZoom()));
                    }
                    else if (idColTrash[i] == ID_COL_DELDATE)
                    {
                        appendHeader(getHeaderName(idColTrash[i]), NULL, (int)round(deldate_size * getZoom()));
                    }
                    else
                    {
                        appendHeader(getHeaderName(idColTrash[i]), NULL, size[j]);
                        j++;
                    }
                }
            }
            inTrash = true;
            onUpdHeader(0, 0, 0); // Force update header
        }
        // If needed remove the deletion and original path headers if we are not in trash can
        else
        {
            // Not in a search list
            if (!(options & FILELIST_SEARCH) && (getNumHeaders() == (int)nbColsTrash))
            {
                origpath_size = unzoomedHeaderSize(1);
                deldate_size = unzoomedHeaderSize(2);
                removeHeader(1);
                removeHeader(1);

                // Change back the sort function to default if necessary
                if ((sortfunc == ascendingOrigpath) || (sortfunc == ascendingOrigpathMix) ||
                    (sortfunc == descendingOrigpath) || (sortfunc == descendingOrigpathMix))
                {
                    sortfunc = ascendingCase;
                    setSortHeader(getHeaderIndex(ID_COL_NAME));
                }
                if ((sortfunc == ascendingDeldate) || (sortfunc == ascendingDeldateMix) ||
                    (sortfunc == descendingDeldate) || (sortfunc == descendingDeldateMix))
                {
                    sortfunc = ascendingCase;
                    setSortHeader(getHeaderIndex(ID_COL_NAME));
                }
            }
            inTrash = false;
            onUpdHeader(0, 0, 0); // Force update header
        }

        // Load only directories explicitly expanded by the user.
        for (FXuint folder = 0; folder < folders.size(); folder++)
        {
            FXString folderpath = folders[folder].first;
            FileItem* parent = folders[folder].second;
            dirname = folderpath;
            if (dirname != ROOTDIR)
            {
                dirname += PATHSEPSTRING;
            }
            if (parent && xf_stat(folderpath.text(), &info) == 0)
            {
                folderdates[folderpath] = xf_stat_time(info);
            }

            std::set<FXString> hiddennames;
            if (!(options & FILELIST_SHOWHIDDEN))
            {
                readHiddenNames(folderpath, hiddennames);
            }

            // Get directory stream pointer
            dirp = opendir(folderpath.text());

            // Managed to open directory
            if (dirp)
            {
                // Loop over directory entries
                while ((dp = readdir(dirp)) != NULL)
                {
                    // Directory entry name
                    name = dp->d_name;
                    if (parent && name == "..")
                    {
                        continue;
                    }

                    // Hidden file (.xxx) or directory (. or .yyy) normally not shown,
                    // but directory .. is always shown so we can navigate up or down
                    // Hidden files in the trash can base directory are always shown
                    if ((name[0] == '.') && ((name[1] == 0) || (!((name[1] == '.') && (name[2] == 0)) &&
                                                                !(options & FILELIST_SHOWHIDDEN) &&
                                                                (dirname != trashfileslocation + PATHSEPSTRING))))
                    {
                        continue;
                    }

                    if (!(options & FILELIST_SHOWHIDDEN) && name != ".." && hiddennames.count(name))
                    {
                        continue;
                    }

                    // Build full pathname
                    pathname = FXPath::absolute(dirname + name);

                    // Get file/link info and indicate if it is a link
                    if (xf_lstat(pathname.text(), &linfo) != 0)
                    {
                        continue;
                    }
                    isLink = S_ISLNK(linfo.st_mode);

                    // Find if it is a broken link or a link to a directory
                    isBrokenLink = false;
                    isLinkToDir = false;
                    if (isLink)
                    {
                        if (xf_stat(pathname.text(), &info) != 0)
                        {
                            isBrokenLink = true;
                        }
                        else if (S_ISDIR(info.st_mode))
                        {
                            isLinkToDir = true;
                        }

                        linkpath = xf_cleanpath(xf_readlink(pathname));
                    }
                    else
                    {
                        linkpath = "";
                    }

                    // If not a directory, nor a link to a directory and we want only directories, skip it
                    if (!isLinkToDir && !S_ISDIR(linfo.st_mode) && (options & FILELIST_SHOWDIRS))
                    {
                        continue;
                    }

                    // If directory or link to directory and filter folders option, skip it
                    if ((name != "..") && (isLinkToDir || S_ISDIR(linfo.st_mode)) && filter_folders &&
                        !FXPath::match(pattern, name, matchmode))
                    {
                        continue;
                    }

                    // Does it match the filter pattern?
                    if ((!isLinkToDir && !S_ISDIR(linfo.st_mode)) && (name != ".." &&
                        !FXPath::match(pattern, name, matchmode)))
                    {
                        continue;
                    }

                    // File times
                    filemtime = linfo.st_mtime;
                    filectime = linfo.st_ctime;

                    // Find it, and take it out from the old list if found
                    for (pp = po; (item = *pp) != NULL; pp = &item->link)
                    {
                        if (item->pathname == pathname)
                        {
                            *pp = item->link;
                            item->link = NULL;
                            po = pp;
                            goto fnd;
                        }
                    }

                    // Make new item if we have to
                    item = (FileItem*)createItem(FXString::null, NULL, NULL, NULL);

                    // Append item in list
    fnd:
                    *pn = item;
                    pn = &item->link;

                    item->pathname = pathname;
                    item->parent = parent;
                    item->treeDepth = tree ? (parent ? parent->treeDepth + 1 : 0) : -1;
                    item->expandable = tree && name != ".." && (S_ISDIR(linfo.st_mode) || isLinkToDir);
                    item->expanded = item->expandable && expandedfolders.count(pathname);
                    if (item->expanded)
                    {
                        folders.push_back(std::make_pair(pathname, item));
                    }

                    // Append
                    if (item == curitem)
                    {
                        current = items.no();
                    }
                    if (item == anchoritem)
                    {
                        anchor = items.no();
                    }
                    if (item == extentitem)
                    {
                        extent = items.no();
                    }
                    items.append(item);

                    const FXulong thumbnailVersion = isBrokenLink ? 0 :
                        requestThumbnail(pathname, isLink ? info : linfo);

                    // Update only if forced, or if the item has changed (mtime or ctime)
                    if (force || item->thumbnailVersion != thumbnailVersion || (item->date != filemtime) ||
                        (item->cdate != filectime))
                    {
                        // Obtain user name
                        usrid = FXSystem::userName(linfo.st_uid);

                        // Obtain group name
                        grpid = FXSystem::groupName(linfo.st_gid);

                        // Permissions (caution : we don't use the FXSystem::modeString() function because
                        // it seems to be incompatible with the info.st_mode format)
                        perms = xf_permissions(linfo.st_mode);

                        // Mod time
                        mod = FXSystem::time(timeformat.text(), filemtime);

                        // If we are in trash can, obtain the deletion time and the original path
                        deldate = 0;
                        del = "";
                        ext = "";
                        origpath = "";
                        FXString delstr = "";
                        if (inTrash)
                        {
                            // Obtain trash base name and sub path
                            FXString subpath = dirname;
                            subpath.erase(0, trashfileslocation.length() + 1);
                            FXString trashbasename = subpath.before('/');
                            if (trashbasename == "")
                            {
                                trashbasename = name;
                            }
                            subpath.erase(0, trashbasename.length());

                            // Read the .trashinfo file
                            FILE* fp;
                            char line[1024];
                            FXbool success = true;
                            FXString trashinfopathname = trashinfolocation + PATHSEPSTRING + trashbasename + ".trashinfo";
                            if ((fp = fopen(trashinfopathname.text(), "r")) != NULL)
                            {
                                // Read the first three lines and get the strings
                                if (fgets(line, sizeof(line), fp) == NULL)
                                {
                                    success = false;
                                }
                                if (fgets(line, sizeof(line), fp) == NULL)
                                {
                                    success = false;
                                }
                                if (success)
                                {
                                    origpath = line;
                                    origpath = origpath.after('=');
                                    origpath = origpath.before('\n');
                                }
                                if (fgets(line, sizeof(line), fp) == NULL)
                                {
                                    success = false;
                                }
                                if (success)
                                {
                                    delstr = line;
                                    delstr = delstr.after('=');
                                    delstr = delstr.before('\n');
                                }
                                fclose(fp);
                            }

                            // Possibly include sub path in the original path
                            if (subpath == "")
                            {
                                origpath = origpath + subpath;
                            }
                            else
                            {
                                origpath = origpath + subpath + name;
                            }
                            if (delstr == "")
                            {
                                origpath = "";
                            }

                            // Special case
                            if (name == "..")
                            {
                                origpath = "";
                                delstr = "";
                            }

                            // Convert date
                            deldate = xf_deltime(delstr);
                            if (deldate != 0)
                            {
                                del = FXSystem::time(timeformat.text(), deldate);
                            }

                            // Obtain the extension for files only
                            if (!S_ISDIR(linfo.st_mode))
                            {
                                ext = "";
                                if (dirname == trashfileslocation)
                                {
                                    ext = FXPath::extension(pathname.rbefore('_'));
                                }
                                if (ext == "")
                                {
                                    ext = FXPath::name(pathname).rafter('.', 2).lower();
                                    if ((ext == "tar.gz") || (ext == "tar.bz2") || (ext == "tar.xz") ||
                                        (ext == "tar.zst") || (ext == "tar.z")) // Special cases
                                    {
                                        // Do nothing
                                    }
                                    else
                                    {
                                        ext = FXPath::extension(pathname).lower();
                                    }
                                }
                            }
                        }
                        else
                        {
                            // Obtain the extension for files only
                            if (!S_ISDIR(linfo.st_mode))
                            {
                                ext = FXPath::name(pathname).rafter('.', 2).lower();
                                if ((ext == "tar.gz") || (ext == "tar.bz2") || (ext == "tar.xz") ||
                                    (ext == "tar.zst") || (ext == "tar.z")) // Special cases
                                {
                                    // Do nothing
                                }
                                else
                                {
                                    ext = FXPath::extension(pathname).lower();
                                }
                            }
                        }

                        // Obtain the stat info on the file or the referred file if it is a link
                        if (xf_stat(pathname.text(), &info) != 0)
                        {
                            // Except in the case of a broken link
                            if (isBrokenLink)
                            {
                                xf_lstat(pathname.text(), &info);
                            }
                            else
                            {
                                continue;
                            }
                        }

                        // Set item flags from the obtained info or linfo
                        if (S_ISDIR(info.st_mode))
                        {
                            item->state |= FileItem::FOLDER;
                        }
                        else
                        {
                            item->state &= ~FileItem::FOLDER;
                        }
                        if (S_ISLNK(linfo.st_mode))
                        {
                            item->state |= FileItem::SYMLINK;
                        }
                        else
                        {
                            item->state &= ~FileItem::SYMLINK;
                        }
                        if (S_ISCHR(info.st_mode))
                        {
                            item->state |= FileItem::CHARDEV;
                        }
                        else
                        {
                            item->state &= ~FileItem::CHARDEV;
                        }
                        if (S_ISBLK(info.st_mode))
                        {
                            item->state |= FileItem::BLOCKDEV;
                        }
                        else
                        {
                            item->state &= ~FileItem::BLOCKDEV;
                        }
                        if (S_ISFIFO(info.st_mode))
                        {
                            item->state |= FileItem::FIFO;
                        }
                        else
                        {
                            item->state &= ~FileItem::FIFO;
                        }
                        if (S_ISSOCK(info.st_mode))
                        {
                            item->state |= FileItem::SOCK;
                        }
                        else
                        {
                            item->state &= ~FileItem::SOCK;
                        }
                        if ((info.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) &&
                            !(S_ISDIR(info.st_mode) || S_ISCHR(info.st_mode) ||
                              S_ISBLK(info.st_mode) ||
                              S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)))
                        {
                            item->state |= FileItem::EXECUTABLE;
                        }
                        else
                        {
                            item->state &= ~FileItem::EXECUTABLE;
                        }

                        // We can drag items
                        item->state |= FileItem::DRAGGABLE;

                        // Assume no associations
                        fileassoc = NULL;

                        // Determine icons and type
                        if (item->state & FileItem::FOLDER)
                        {
                            if (!xf_isreadexecutable(pathname))
                            {
                                big = bigfolderlockedicon;
                                mini = minifolderlockedicon;
                                filetype = _("Folder");
                            }
                            else
                            {
                                big = bigfoldericon;
                                mini = minifoldericon;
                                filetype = _("Folder");
                            }
                        }
                        else if (item->state & FileItem::CHARDEV)
                        {
                            big = bigchardevicon;
                            mini = minichardevicon;
                            filetype = _("Character Device");
                        }
                        else if (item->state & FileItem::BLOCKDEV)
                        {
                            big = bigblockdevicon;
                            mini = miniblockdevicon;
                            filetype = _("Block Device");
                        }
                        else if (item->state & FileItem::FIFO)
                        {
                            big = bigpipeicon;
                            mini = minipipeicon;
                            filetype = _("Named Pipe");
                        }
                        else if (item->state & FileItem::SOCK)
                        {
                            big = bigsocketicon;
                            mini = minisocketicon;
                            filetype = _("Socket");
                        }
                        else if (item->state & FileItem::EXECUTABLE)
                        {
                            big = bigexecicon;
                            mini = miniexecicon;
                            filetype = _("Executable");
                            if (associations)
                            {
                                fileassoc = associations->findFileBinding(pathname.text());
                            }
                        }
                        else
                        {
                            big = bigdocicon;
                            mini = minidocicon;
                            filetype = _("Document");
                            if (associations)
                            {
                                // Possibly strip the '_' suffix when we are in trash root
                                if (dirname == trashfileslocation)
                                {
                                    FXString stripname = pathname.rbefore('_');
                                    if (stripname == "")
                                    {
                                        fileassoc = associations->findFileBinding(pathname.text());
                                    }
                                    else
                                    {
                                        fileassoc = associations->findFileBinding(stripname.text());
                                    }
                                }
                                else
                                {
                                    fileassoc = associations->findFileBinding(pathname.text());
                                }
                            }
                        }

                        // If association is found, use it
                        if (fileassoc)
                        {
                            // Don't use associations when the file name is also an extension name (ex: zip, rar, tar, etc.)
                            // and is not executable
                            if (!(FXPath::name(pathname) == fileassoc->key) || !(item->state & FileItem::EXECUTABLE))
                            {
                                if ((fileassoc->extension != "") || !(item->state & FileItem::EXECUTABLE))
                                {
                                    filetype = fileassoc->extension.text();
                                }
                                if (fileassoc->bigicon)
                                {
                                    big = fileassoc->bigicon;
                                }
                                if (fileassoc->miniicon)
                                {
                                    mini = fileassoc->miniicon;
                                }
                            }
                        }

                        // Symbolic links have a specific type
                        if (isBrokenLink)
                        {
                            filetype = _("Broken Link");
                        }
                        else if (isLink)
                        {
                            // Referred file is executable
                            if (item->state & FileItem::EXECUTABLE)
                            {
                                filetype = FXString(_("Link to ")) + _("Executable");
                            }
                            else
                            {
                                if (associations)
                                {
                                    // Don't forget to remove trailing '/' here!
                                    fileassoc = associations->findFileBinding(linkpath.text());
                                    if (fileassoc && (fileassoc->extension != ""))
                                    {
                                        filetype = _("Link to ") + fileassoc->extension;

                                        if (fileassoc->bigicon)
                                        {
                                            big = fileassoc->bigicon;
                                        }
                                        if (fileassoc->miniicon)
                                        {
                                            mini = fileassoc->miniicon;
                                        }
                                    }
                                    // If no association found, get the link file type from the referred file type
                                    else
                                    {
                                        if (item->state & FileItem::FOLDER)
                                        {
                                            filetype = _("Folder");
                                        }
                                        else if (item->state & FileItem::CHARDEV)
                                        {
                                            filetype = _("Character Device");
                                        }
                                        else if (item->state & FileItem::BLOCKDEV)
                                        {
                                            filetype = _("Block Device");
                                        }
                                        else if (item->state & FileItem::FIFO)
                                        {
                                            filetype = _("Named Pipe");
                                        }
                                        else if (item->state & FileItem::SOCK)
                                        {
                                            filetype = _("Socket");
                                        }
                                        else if (item->state & FileItem::EXECUTABLE)
                                        {
                                            filetype = _("Executable");
                                        }
                                        else
                                        {
                                            filetype = _("Document");
                                        }

                                        filetype = _("Link to ") + filetype;
                                    }
                                }
                            }
                        }

                        // Directories display an item count instead of their size in bytes.
                        FXString hsize;
                        if (S_ISDIR(linfo.st_mode) || isLinkToDir)
                        {
                            hsize = folderCountLabel(item->itemcount);
                        }
                        else if (S_ISLNK(linfo.st_mode))
                        {
                            item->itemcount = -1;
                        }
                        else
                        {
                            item->itemcount = -1;
                            char size[64];
    #if __WORDSIZE == 64
                            snprintf(size, sizeof(size), "%lu", (FXulong)linfo.st_size);
    #else
                            snprintf(size, sizeof(size), "%llu", (FXulong)linfo.st_size);
    #endif
                            hsize = xf_humansize(size);
                        }

                        // Set item icons
                        if (isLink)
                        {
                            if (isBrokenLink)
                            {
                                item->setBigIcon(bigbrokenlinkicon);
                                item->setMiniIcon(minibrokenlinkicon);
                            }
                            else
                            {
                                item->setBigIcon(big, false, biglinkbadgeicon);
                                item->setMiniIcon(mini, false, minilinkbadgeicon);
                            }
                        }
                        else
                        {
                            item->setBigIcon(big);
                            item->setMiniIcon(mini);
                        }

                        item->thumbnailVersion = thumbnailVersion;
                        installThumbnail(item, pathname);

                        // Set other item attributes
                        item->size = (FXulong)linfo.st_size;
                        item->assoc = fileassoc;
                        item->date = filemtime;
                        item->cdate = filectime;
                        item->deldate = deldate;

    #if defined(linux)
                        // Mounted devices may have a specific icon
                        if (mtdevices->find(pathname.text()))
                        {
                            filetype = _("Mount Point");

                            if (xf_strequal(mtdevices->find(pathname.text()), "cifs"))
                            {
                                item->setBigIcon(bignetdriveicon);
                                item->setMiniIcon(mininetdriveicon);
                            }
                            else
                            {
                                item->setBigIcon(bigharddriveicon);
                                item->setMiniIcon(miniharddriveicon);
                            }
                        }

                        // Devices found in fstab may have a specific icon
                        if (fsdevices->find(pathname.text()))
                        {
                            filetype = _("Mount Point");

                            if (xf_strequal(fsdevices->find(pathname.text()), "harddrive"))
                            {
                                item->setBigIcon(bigharddriveicon);
                                item->setMiniIcon(miniharddriveicon);
                            }
                            else if (xf_strequal(fsdevices->find(pathname.text()), "nfsdisk"))
                            {
                                item->setBigIcon(bignetdriveicon);
                                item->setMiniIcon(mininetdriveicon);
                            }
                            else if (xf_strequal(fsdevices->find(pathname.text()), "smbdisk"))
                            {
                                item->setBigIcon(bignetdriveicon);
                                item->setMiniIcon(mininetdriveicon);
                            }
                            else if (xf_strequal(fsdevices->find(pathname.text()), "floppy"))
                            {
                                item->setBigIcon(bigfloppyicon);
                                item->setMiniIcon(minifloppyicon);
                            }
                            else if (xf_strequal(fsdevices->find(pathname.text()), "cdrom"))
                            {
                                item->setBigIcon(bigcdromicon);
                                item->setMiniIcon(minicdromicon);
                            }
                            else if (xf_strequal(fsdevices->find(pathname.text()), "zip"))
                            {
                                item->setBigIcon(bigzipdiskicon);
                                item->setMiniIcon(minizipdiskicon);
                            }
                        }
    #endif

                        // Order labels
                        setItemLabels(idCol, idColTrash, inTrash, name, "", hsize, filetype, ext, mod, usrid, grpid,
                                      perms, linkpath, origpath, del, pathname, labels);

                        // Set labels
                        // NB : Item del is empty if we are not in trash can
                        //      Item pathname is not displayed but is used in the tooltip

                        item->label.format("%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s",
                                           labels[0].text(), labels[1].text(), labels[2].text(), labels[3].text(),
                                           labels[4].text(), labels[5].text(), labels[6].text(), labels[7].text(),
                                           labels[8].text(), labels[9].text(), labels[10].text(), labels[11].text());

                        // Dotdot folders have a specific icon
                        if ((name[0] == '.') && (name[1] == '.') && (name[2] == 0))
                        {
                            item->setBigIcon(bigfolderupicon);
                            item->setMiniIcon(minifolderupicon);
                        }
                    }

                    // Create item
                    if (id())
                    {
                        item->create();
                    }

                }
                closedir(dirp);
            }
        }
    }

    // Wipe items remaining in list:- they have disappeared!!
    for (item = oldlist; item; item = link)
    {
        link = item->link;
        delete item;
    }

    // Validate
    if (current >= items.no())
    {
        current = -1;
    }
    if (anchor >= items.no())
    {
        anchor = -1;
    }
    if (extent >= items.no())
    {
        extent = -1;
    }

    // Remember new list
    list = newlist;

    // Gotta recalc size of content
    recalc();
    submitThumbnailListing();
    submitFolderCounts(true);
}
