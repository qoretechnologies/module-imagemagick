/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ImageMagickHelper.cpp ImageMagick helper utilities implementation */
/*
    Qore imagemagick module

    Copyright (C) 2026 Qore Technologies, s.r.o.

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in
    all copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
    DEALINGS IN THE SOFTWARE.
*/

#include "ImageMagickHelper.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <zlib.h>

// the module's limits: those of the security policy that Linux distributions install, and the number of images;
// without a policy, ImageMagick takes all of the memory and the disk
static const struct {
    ResourceType type;
    const char* env;
    MagickSizeType limit;
} resource_limits[] = {
    {MemoryResource, "MAGICK_MEMORY_LIMIT", 1024ULL * 1024 * 1024},
    {MapResource, "MAGICK_MAP_LIMIT", 2048ULL * 1024 * 1024},
    {AreaResource, "MAGICK_AREA_LIMIT", 256ULL * 1000 * 1000},
    {DiskResource, "MAGICK_DISK_LIMIT", 8192ULL * 1024 * 1024},
    {WidthResource, "MAGICK_WIDTH_LIMIT", 32000},
    {HeightResource, "MAGICK_HEIGHT_LIMIT", 32000},
    // 10000 images, as ImageMagick allows less than the limit; the memory for the pixels does not include the 13 KB or
    // so that it needs for each image itself
    {ListLengthResource, "MAGICK_LIST_LENGTH_LIMIT", 10001},
};

static std::atomic<int64> time_limit{IM_DEFAULT_TIME_LIMIT};

void setResourceLimits() {
    for (const auto& i : resource_limits) {
        // ImageMagick never sets a limit above that of the security policy
        if (!getenv(i.env) && GetMagickResourceLimit(i.type) > i.limit) {
            SetMagickResourceLimit(i.type, i.limit);
        }
    }
    setTimeLimit(IM_DEFAULT_TIME_LIMIT);
}

int64 getTimeLimit() {
    return time_limit.load(std::memory_order_relaxed);
}

void setTimeLimit(int64 ms) {
    // 0 is no limit in some versions of ImageMagick
    MagickSizeType policy = GetMagickResourceLimit(TimeResource);
    if (policy && policy < static_cast<MagickSizeType>(ms) / 1000) {
        ms = static_cast<int64>(policy) * 1000;
    }
    time_limit.store(ms, std::memory_order_relaxed);
}

static int64 nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

ImageMonitor::~ImageMonitor() {
    refusal.clear();
}

void ImageMonitor::refuse(ExceptionSink& xsink) {
    int none = None;
    if (stopped.compare_exchange_strong(none, Refused, std::memory_order_acq_rel)) {
        refusal.assimilate(xsink);
    } else {
        xsink.clear();
    }
}

void ImageMonitor::start() {
    int64 ms = getTimeLimit();
    // a call that doesn't check whether it was stopped must not stop the next one
    refusal.clear();
    stopped.store(None, std::memory_order_relaxed);
    limit.store(ms, std::memory_order_relaxed);
    deadline.store(nowMs() + ms, std::memory_order_relaxed);
}

void ImageMonitor::attach(ImageInfo* info) {
    SetImageInfoProgressMonitor(info, callback, this);
}

void ImageMonitor::attach(MagickWand* wand) {
    MagickSetProgressMonitor(wand, callback, this);
    if (MagickGetNumberImages(wand) == 0) {
        return;
    }
    ssize_t saved_idx = MagickGetIteratorIndex(wand);
    MagickResetIterator(wand);
    while (MagickNextImage(wand) != MagickFalse) {
        MagickSetImageProgressMonitor(wand, callback, this);
    }
    if (saved_idx >= 0) {
        MagickSetIteratorIndex(wand, saved_idx);
    } else {
        MagickResetIterator(wand);
    }
}

MagickBooleanType ImageMonitor::callback(const char* tag, const MagickOffsetType offset, const MagickSizeType size,
        void* client_data) {
    ImageMonitor* self = static_cast<ImageMonitor*>(client_data);
    int reason = None;
    if (qore_check_cancel(nullptr, "image processing")) {
        reason = Cancelled;
    } else if (nowMs() >= self->deadline.load(std::memory_order_relaxed)) {
        reason = Expired;
    }
    if (reason == None) {
        // once stopped, the call stays stopped: ImageMagick can go on with the next step
        return self->stopped.load(std::memory_order_acquire) == None ? MagickTrue : MagickFalse;
    }
    int none = None;
    self->stopped.compare_exchange_strong(none, reason, std::memory_order_acq_rel);
    return MagickFalse;
}

bool ImageMonitor::proceed() {
    return callback(nullptr, 0, 0, this) != MagickFalse;
}

bool ImageMonitor::check(ExceptionSink* xsink) {
    int reason = stopped.exchange(None, std::memory_order_acq_rel);
    if (reason == None) {
        return false;
    }
    if (reason == Refused) {
        xsink->assimilate(refusal);
    } else if (reason == Cancelled) {
        xsink->raiseException("PROGRAM-INTERRUPTED", "ImageMagick operation interrupted");
    } else {
        xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the call was stopped as it reached the time limit "
            "of " QLLD " ms for one call (see MagickImage::getLimits())", limit.load(std::memory_order_relaxed));
    }
    return true;
}

//! counts what the decoders of PNG, MNG, JNG, TIFF, JPEG and PNM data keep or unpack beside the pixels
class MetadataCounter {
public:
    //! the monitor stops the count
    DLLLOCAL explicit MetadataCounter(ImageMonitor& monitor) : monitor(monitor) {
    }

    //! counts the data; returns false if a limit is exceeded or if the call was stopped
    /** Other formats can hold such data, too (BMP does), and their data can start with anything, so its mark is looked
        for in all of the data
    */
    DLLLOCAL bool count(const unsigned char* p, size_t len) {
        // the marks of the three formats differ in the first four bytes only
        static const unsigned char mark[] = {'N', 'G', '\r', '\n', 0x1a, '\n'};
        constexpr size_t start = 2;
        const unsigned char* end = p + len;
        bool mng = false;
        for (const unsigned char* i = p; i != end;) {
            // in parts, so that the search can be stopped
            const unsigned char* part = i + std::min(static_cast<size_t>(end - i), size_t(WorkSize));
            const unsigned char* found = std::search(i, part, mark, mark + sizeof(mark));
            if (!work(found - i)) {
                return false;
            }
            if (found == part) {
                // a mark can start at the end of this part
                i = part == end ? end : part - (sizeof(mark) - 1);
                continue;
            }
            i = found + 1;
            if (found - p < static_cast<ptrdiff_t>(start)) {
                continue;
            }
            const unsigned char* data = found + sizeof(mark);
            bool ok = true;
            if (found[-2] == 0x8a && found[-1] == 'M') {
                // this goes to the end of the value, so all later marks are in it
                ok = mng || countMng(data, end - data);
                mng = true;
            } else if ((found[-2] == 0x89 && found[-1] == 'P') || (found[-2] == 0x8b && found[-1] == 'J')) {
                ok = countChunks(data, end - data);
            }
            if (!ok) {
                return false;
            }
        }
        if (len >= 2 && p[0] == 0xff && p[1] == 0xd8) {
            return countJpeg(p + 2, len - 2);
        }
        if (len >= 2 && p[0] == 'P') {
            return countPnm(p, len);
        }
        if (len >= 2 && isBmp(p)) {
            return countBmp(p, len);
        }
        // an icon or a cursor
        if (len >= 6 && !p[0] && !p[1] && (p[2] == 1 || p[2] == 2) && !p[3]) {
            return countIcons(p, len);
        }
        return countTiff(p, len);
    }

    //! returns the number of images in TIFF data that were counted
    DLLLOCAL MagickSizeType getPages() const {
        return pages;
    }

    //! returns true if there is a loop
    DLLLOCAL bool hasLoop() const {
        return has_loop;
    }

    //! returns true if there are too many comments and profiles
    DLLLOCAL bool hasTooManyParts() const {
        return parts > IM_METADATA_PARTS;
    }

    //! returns true if there was not enough memory
    DLLLOCAL bool noMemory() const {
        return no_memory;
    }

private:
    //! how much is done until it is checked whether the call was stopped
    static constexpr size_t WorkSize = 1024 * 1024;

    ImageMonitor& monitor;

    //! what was done since the last check
    size_t done = 0;

    //! what can still be unpacked
    uint64_t left = IM_METADATA_LIMIT;

    //! what the directories of TIFF data can still name without naming a part of the data more than once
    uint64_t named = 0;

    //! the images in TIFF data
    MagickSizeType pages = 0;

    //! the comments and profile segments in JPEG and PNM data
    unsigned parts = 0;

    bool no_memory = false;
    bool has_loop = false;

    //! what a chunk counts at least, so that the time for data with many chunks is limited, too
    static constexpr uint64_t ChunkSize = 16;

    //! the first chunk of a PNG image, which has a fixed size: length, name, data and checksum
    static constexpr size_t HeaderChunkSize = 8 + 13 + 4;

    DLLLOCAL static size_t be32(const unsigned char* p) {
        return (static_cast<size_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
    }

    DLLLOCAL static size_t le32(const unsigned char* p) {
        return (static_cast<size_t>(p[3]) << 24) | (p[2] << 16) | (p[1] << 8) | p[0];
    }

    //! returns false if the call was stopped
    DLLLOCAL bool work(size_t size) {
        done += size;
        if (done < WorkSize) {
            return true;
        }
        done = 0;
        return monitor.proceed();
    }

    DLLLOCAL bool add(uint64_t size) {
        if (size > left) {
            return false;
        }
        left -= size;
        return work(size);
    }

    //! the byte order and the sizes of TIFF data
    struct TiffFormat {
        const unsigned char* p;
        size_t len;
        bool big_endian;
        //! the size of an offset: 4, or 8 in BigTIFF data
        unsigned offset_size;

        //! reads a number that is in the data
        DLLLOCAL uint64_t get(uint64_t pos, unsigned size) const {
            assert(pos <= len && size <= len - pos);
            uint64_t rv = 0;
            for (unsigned i = 0; i < size; ++i) {
                rv = (rv << 8) | p[pos + (big_endian ? i : size - 1 - i)];
            }
            return rv;
        }

        DLLLOCAL bool has(uint64_t pos, uint64_t size) const {
            return pos <= len && size <= len - pos;
        }
    };

    //! adds the size of what a TIFF directory names
    /** Parts of the data that are named once are not larger than the data together, so ordinary data always passes;
        what is named more than once counts for the limit
    */
    DLLLOCAL bool addNamed(uint64_t size) {
        uint64_t once = std::min(size, named);
        named -= once;
        return work(once) && add(size - once);
    }

    //! counts the directories of TIFF data, each of which is an image
    /** The decoder reads all values that a directory names, and keeps the text and the profiles for each image; any
        number of directories can name the same ones
    */
    DLLLOCAL bool countTiff(const unsigned char* p, size_t len) {
        if (len < 8) {
            return true;
        }
        TiffFormat t{p, len, p[0] == 'M', 4};
        // the last one is the mark of Microsoft Office document images, which the decoder also reads
        if (memcmp(p, "II", 2) && memcmp(p, "MM", 2) && memcmp(p, "EP", 2)) {
            return true;
        }
        uint64_t version = t.get(2, 2);
        uint64_t next;
        if (version == 43 && len >= 16) {
            t.offset_size = 8;
            next = t.get(8, 8);
        } else if (version == 42) {
            next = t.get(4, 4);
        } else {
            return true;
        }
        named = len;
        MagickSizeType max = getImageCountLimit();
        // directories that go round in a circle end at the number of images, too
        while (next) {
            if (++pages > max || !countDirectory(t, next, true)) {
                return false;
            }
        }
        return true;
    }

    //! counts a directory and sets the position of the next one (0 = none)
    DLLLOCAL bool countDirectory(const TiffFormat& t, uint64_t& pos, bool image) {
        const unsigned count_size = t.offset_size == 8 ? 8 : 2;
        const unsigned entry_size = 4 + 2 * t.offset_size;
        uint64_t start = pos;
        pos = 0;
        if (!t.has(start, count_size)) {
            return true;
        }
        uint64_t entries = t.get(start, count_size);
        start += count_size;
        // the decoder doesn't read a directory that is not complete
        if (entries > (t.len - start) / entry_size) {
            return true;
        }
        if (!addNamed(count_size + entries * entry_size + t.offset_size)) {
            return false;
        }
        for (uint64_t i = 0; i < entries; ++i, start += entry_size) {
            uint64_t tag = t.get(start, 2);
            uint64_t type = t.get(start + 2, 2);
            uint64_t count = t.get(start + 4, t.offset_size);
            uint64_t value = start + 4 + t.offset_size;
            unsigned size = getTypeSize(type);
            // the decoder reads no more than there is
            uint64_t bytes = count > t.len / size ? t.len : count * size;
            if (bytes > t.offset_size) {
                value = t.get(value, t.offset_size);
                if (!addNamed(bytes)) {
                    return false;
                }
            }
            // the directories with the EXIF and the GPS data
            if (image && (tag == 34665 || tag == 34853) && (size == 4 || size == 8) && t.has(value, size)) {
                uint64_t sub = t.get(value, size);
                if (!countDirectory(t, sub, false)) {
                    return false;
                }
            }
        }
        if (t.has(start, t.offset_size)) {
            pos = t.get(start, t.offset_size);
        }
        return true;
    }

    //! returns the size of a value of the given type in TIFF data
    DLLLOCAL static unsigned getTypeSize(uint64_t type) {
        switch (type) {
            case 3:     // SHORT
            case 8:     // SSHORT
                return 2;
            case 4:     // LONG
            case 9:     // SLONG
            case 11:    // FLOAT
            case 13:    // IFD
                return 4;
            case 5:     // RATIONAL
            case 10:    // SRATIONAL
            case 12:    // DOUBLE
            case 16:    // LONG8
            case 17:    // SLONG8
            case 18:    // IFD8
                return 8;
            default:    // BYTE, ASCII, SBYTE and UNDEFINED; other types are not read
                return 1;
        }
    }

    //! each entry of an icon is an image of its own; more than one entry can point at the same data
    DLLLOCAL bool countIcons(const unsigned char* p, size_t len) {
        size_t icons = p[4] | (p[5] << 8);
        for (size_t i = 0, pos = 6; i < icons && len - pos >= 16; ++i, pos += 16) {
            size_t size = le32(p + pos + 8);
            size_t offset = le32(p + pos + 12);
            if (offset >= len) {
                continue;
            }
            size = std::min(size, len - offset);
            const unsigned char* icon = p + offset;
            // the decoder takes data with one of these marks as a PNG image and sets the other one itself
            if (size < 8 + HeaderChunkSize || (memcmp(icon, "\x89PNG", 4) && memcmp(icon + 12, "IHDR", 4))) {
                continue;
            }
            if (!countChunks(icon + 8 + HeaderChunkSize, size - 8 - HeaderChunkSize)) {
                return false;
            }
        }
        return true;
    }

    //! counts the chunks of PNG or JNG data
    DLLLOCAL bool countChunks(const unsigned char* p, size_t len) {
        for (size_t pos = 0; len - pos >= 8;) {
            const unsigned char* name = p + pos + 4;
            size_t size = be32(p + pos);
            pos += 8;
            bool last = size > len - pos;
            if (last) {
                size = len - pos;
            }
            if (!add(ChunkSize) || (!isPixelData(name) && !countChunk(name, size))) {
                return false;
            }
            // the data is followed by a checksum
            if (last || !memcmp(name, "IEND", 4) || len - pos - size < 4) {
                break;
            }
            pos += size + 4;
        }
        return true;
    }

    //! counts the text and the profiles in MNG data, and refuses loops
    /** The decoder can go on inside of the pixels of an image that it doesn't read to its end, so the chunks are looked
        for everywhere.  The end of a loop is not always taken as the end, and nothing stops loops without images
    */
    DLLLOCAL bool countMng(const unsigned char* p, size_t len) {
        for (size_t pos = 4; pos < len && len - pos >= 4; ++pos) {
            if (!work(1)) {
                return false;
            }
            const unsigned char* name = p + pos;
            bool loop = !memcmp(name, "LOOP", 4);
            if (!loop && memcmp(name, "tEXt", 4) && memcmp(name, "zTXt", 4) && memcmp(name, "iTXt", 4)
                && memcmp(name, "iCCP", 4) && memcmp(name, "eXIf", 4)) {
                continue;
            }
            size_t size = be32(name - 4);
            if (size > len - pos - 4) {
                // the read ends with an error at a chunk that is not complete
                continue;
            }
            if (loop) {
                // a loop has a level and a number
                if (size > 4) {
                    has_loop = true;
                    return false;
                }
            } else if (!add(ChunkSize) || !countChunk(name, size)) {
                return false;
            }
        }
        return true;
    }

    //! counts a chunk with its name, which is followed by its data
    DLLLOCAL bool countChunk(const unsigned char* name, size_t size) {
        return add(size) && addPacked(name, name + 4, size);
    }

    //! returns true for chunks with pixels, which ImageMagick's own limits count or which it skips (animated PNG)
    DLLLOCAL static bool isPixelData(const unsigned char* name) {
        return !memcmp(name, "IDAT", 4) || !memcmp(name, "JDAT", 4) || !memcmp(name, "JDAA", 4)
            || !memcmp(name, "fdAT", 4);
    }

    //! counts the size of the compressed data in a chunk, if it has any, without keeping it
    DLLLOCAL bool addPacked(const unsigned char* name, const unsigned char* data, size_t size) {
        bool international = !memcmp(name, "iTXt", 4);
        if (!international && memcmp(name, "zTXt", 4) && memcmp(name, "iCCP", 4)) {
            return true;
        }
        // a keyword, then a byte for the method; international text has a flag before it and two more strings after it
        const unsigned char* end = data + size;
        const unsigned char* p = afterString(data, end);
        if (international) {
            if (end - p < 2 || !p[0]) {
                return true;
            }
            p = afterString(afterString(p + 2, end), end);
        } else if (p != end) {
            ++p;
        }
        if (p == end) {
            return true;
        }
        z_stream z;
        memset(&z, 0, sizeof(z));
        if (inflateInit2(&z, MAX_WBITS) != Z_OK) {
            no_memory = true;
            return false;
        }
        bool ok = true;
        unsigned char out[16384];
        // the size of a chunk is a 32-bit number
        z.next_in = const_cast<unsigned char*>(p);
        z.avail_in = static_cast<uInt>(end - p);
        int rc;
        do {
            z.next_out = out;
            z.avail_out = sizeof(out);
            rc = inflate(&z, Z_NO_FLUSH);
            ok = add(sizeof(out) - z.avail_out);
        } while (ok && rc == Z_OK);
        inflateEnd(&z);
        return ok;
    }

    //! counts a comment or a profile segment, for which the decoder goes over all that it collected before
    DLLLOCAL bool addPart(size_t size) {
        return ++parts <= IM_METADATA_PARTS && add(size);
    }

    //! returns true if two bytes start a BMP image; ImageMagick ignores their case
    DLLLOCAL static bool isBmp(const unsigned char* p) {
        static const char* const magick[] = {"BA", "BM", "CI", "CP", "IC", "PI"};
        for (const char* m : magick) {
            if (toupper(p[0]) == m[0] && toupper(p[1]) == m[1]) {
                return true;
            }
        }
        return false;
    }

    //! counts the comments and profiles of JPEG data in BMP data
    /** Only printers use such data.  The position where the JPEG data starts depends on the header, so all bytes after
        the header that can start a segment count
    */
    DLLLOCAL bool countBmp(const unsigned char* p, size_t len) {
        // the header has the compression at a fixed position; 4 is JPEG
        constexpr size_t compression = 30;
        size_t pos = 0;
        for (; len - pos >= compression + 4; ++pos) {
            if (!work(1)) {
                return false;
            }
            if (le32(p + pos + compression) == 4 && isBmp(p + pos)) {
                break;
            }
        }
        if (len - pos < compression + 4) {
            return true;
        }
        for (pos += compression + 4; len - pos >= 4; ++pos) {
            if (!work(1) || (p[pos] == 0xff && isPart(p[pos + 1]) && !addPart(0))) {
                return false;
            }
        }
        return true;
    }

    //! returns true if a JPEG marker starts a comment or application data, such as a profile
    DLLLOCAL static bool isPart(unsigned char marker) {
        return marker == 0xfe || (marker >= 0xe0 && marker <= 0xef);
    }

    //! counts the comments and profiles in JPEG data, after the marker of its start
    DLLLOCAL bool countJpeg(const unsigned char* p, size_t len) {
        const unsigned char* end = p + len;
        while (p != end) {
            if (!work(1)) {
                return false;
            }
            // as in the decoder, all bytes before a marker are skipped; compressed pixels have none
            if (*p++ != 0xff) {
                continue;
            }
            while (p != end && *p == 0xff) {
                ++p;
                if (!work(1)) {
                    return false;
                }
            }
            if (p == end) {
                break;
            }
            unsigned char marker = *p++;
            // markers without data: a zero byte in the pixels, TEM, and the restart markers
            if (marker <= 1 || (marker >= 0xd0 && marker <= 0xd8)) {
                continue;
            }
            if (marker == 0xd9 || end - p < 2) {
                break;
            }
            // the size includes its own two bytes
            size_t size = (p[0] << 8) | p[1];
            p += 2;
            size = std::min(size > 2 ? size - 2 : 0, static_cast<size_t>(end - p));
            if (isPart(marker) && !addPart(size)) {
                return false;
            }
            p += marker == 0xed ? getPhotoshopSize(p, size) : size;
        }
        return true;
    }

    //! returns how much of an APP13 segment the decoder takes: it goes on after the name if there is not enough data
    DLLLOCAL static size_t getPhotoshopSize(const unsigned char* p, size_t size) {
        constexpr size_t name = 10;
        if (size <= 14) {
            return size;
        }
        size_t rest = size - name;
        return rest <= 10 || (rest <= 15 && !strncasecmp(reinterpret_cast<const char*>(p), "Photoshop ", name))
            ? name : size;
    }

    //! reads the bytes of PNM data as the decoder does
    struct PnmReader {
        const unsigned char* p;
        const unsigned char* end;

        //! returns the next byte or -1
        DLLLOCAL int get() {
            return p == end ? -1 : *p++;
        }
    };

    DLLLOCAL static bool isPnmSpace(int c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r';
    }

    //! skips a comment and returns the byte that ended it
    DLLLOCAL int skipPnmComment(PnmReader& in, bool& ok) {
        const unsigned char* start = in.p;
        int c;
        do {
            c = in.get();
        } while (c != -1 && c != '\n' && c != '\r');
        ok = ok && addPart(in.p - start);
        return c;
    }

    //! reads a number; a bitmap has one digit for each
    DLLLOCAL uint64_t readPnmNumber(PnmReader& in, bool digit, bool& ok) {
        const unsigned char* start = in.p;
        int c;
        do {
            c = in.get();
            if (c == '#') {
                c = skipPnmComment(in, ok);
            }
        } while (ok && isPnmSpace(c));
        uint64_t value = 0;
        if (!digit) {
            while (c >= '0' && c <= '9') {
                // ImageMagick ignores the digits that are too many
                if (value <= INT_MAX / 10) {
                    value *= 10;
                    if (value <= static_cast<uint64_t>(INT_MAX - (c - '0'))) {
                        value += c - '0';
                    }
                }
                c = in.get();
            }
            if (c == '#') {
                skipPnmComment(in, ok);
            }
        }
        ok = ok && work(in.p - start);
        return value;
    }

    //! the header of a PNM image
    struct PnmHeader {
        uint64_t columns = 0;
        uint64_t rows = 0;
        uint64_t max = 1;
        unsigned channels = 3;
    };

    //! reads the header of a PAM image, which has names and values
    DLLLOCAL void readPamHeader(PnmReader& in, PnmHeader& h, bool& ok) {
        bool has_type = false;
        const unsigned char* start = in.p;
        for (int c = in.get(); ok && c != -1; c = in.get()) {
            while (isspace(c)) {
                c = in.get();
            }
            if (c == '#') {
                while (ok && c == '#') {
                    skipPnmComment(in, ok);
                    c = in.get();
                }
                while (isspace(c)) {
                    c = in.get();
                }
            }
            std::string name;
            do {
                addPamByte(name, c);
                c = in.get();
            } while (isalnum(c));
            if (!strcasecmp(name.c_str(), "endhdr")) {
                break;
            }
            while (isspace(c)) {
                c = in.get();
            }
            std::string value;
            while (isalnum(c) || c == '_') {
                addPamByte(value, c);
                c = in.get();
            }
            if (!strcasecmp(name.c_str(), "height")) {
                h.rows = strtoull(value.c_str(), nullptr, 10);
            } else if (!strcasecmp(name.c_str(), "width")) {
                h.columns = strtoull(value.c_str(), nullptr, 10);
            } else if (!strcasecmp(name.c_str(), "maxval")) {
                h.max = strtoull(value.c_str(), nullptr, 10);
            } else if (!has_type && !strcasecmp(name.c_str(), "tupltype")) {
                static const struct {
                    const char* name;
                    unsigned channels;
                } types[] = {
                    {"BLACKANDWHITE", 1}, {"BLACKANDWHITE_ALPHA", 2}, {"GRAYSCALE", 1}, {"GRAYSCALE_ALPHA", 2},
                    {"RGB_ALPHA", 4}, {"CMYK", 4}, {"CMYK_ALPHA", 5},
                };
                for (const auto& i : types) {
                    if (!strcasecmp(value.c_str(), i.name)) {
                        h.channels = i.channels;
                        has_type = true;
                    }
                }
            }
            ok = ok && work(in.p - start);
            start = in.p;
        }
    }

    //! adds a byte to a name or a value, whose size is limited
    DLLLOCAL static void addPamByte(std::string& str, int c) {
        if (str.size() < MagickPathExtent - 1) {
            str += static_cast<char>(c);
        }
    }

    //! counts the comments in PNM data
    /** Comments can be in the header of each image, and between the numbers if the pixels are text.  Binary pixels can
        have any bytes, so they are skipped by their size as the decoder reads them
    */
    DLLLOCAL bool countPnm(const unsigned char* p, size_t len) {
        PnmReader in = {p + 1, p + len};
        bool ok = true;
        while (ok) {
            int format = in.get();
            PnmHeader h;
            if (format == '7') {
                readPamHeader(in, h, ok);
            } else {
                bool alpha = in.get() == '4';
                h.columns = readPnmNumber(in, false, ok);
                h.rows = readPnmNumber(in, false, ok);
                if (format == 'F' || format == 'f' || format == 'H' || format == 'h') {
                    // a line with the scale
                    for (int i = 0, c = 0; i < 31 && c != -1 && c != '\n' && c != '\r'; ++i) {
                        c = in.get();
                    }
                    h.channels = format == 'f' || format == 'h' ? 1 : (alpha ? 4 : 3);
                } else if (format != '1' && format != '4') {
                    h.max = readPnmNumber(in, false, ok);
                }
            }
            if (!ok) {
                return false;
            }
            if (!h.columns || !h.rows || !h.max) {
                // the decoder refuses this
                return true;
            }
            uint64_t row;
            switch (format) {
                case '1':
                case '2':
                case '3':
                    // the numbers end at the latest with the data; three for each pixel with colors
                    for (uint64_t y = 0; y < h.rows && in.p != in.end; ++y) {
                        for (uint64_t x = 0; x < h.columns && in.p != in.end; ++x) {
                            for (int i = 0; i < (format == '3' ? 3 : 1); ++i) {
                                readPnmNumber(in, format == '1', ok);
                                if (!ok) {
                                    return false;
                                }
                            }
                        }
                    }
                    // the next image starts after the end of the line, or at its mark
                    for (int c = 0; c != -1 && c != '\n' && c != 'P';) {
                        c = in.get();
                        if (!work(1)) {
                            return false;
                        }
                    }
                    row = 0;
                    break;
                case '4':
                    row = h.columns / 8 + (h.columns % 8 ? 1 : 0);
                    break;
                case '5':
                case '6':
                case '7':
                    if (format == '5') {
                        h.channels = 1;
                    }
                    row = getPnmRow(h.columns, h.channels, h.max <= 0xff ? 1 : (h.max <= 0xffff ? 2 : 4), in);
                    break;
                case 'F':
                case 'f':
                    row = getPnmRow(h.columns, h.channels, 4, in);
                    break;
                case 'H':
                case 'h':
                    row = getPnmRow(h.columns, h.channels, 2, in);
                    break;
                default:
                    return true;
            }
            if (row) {
                if (h.rows > static_cast<uint64_t>(in.end - in.p) / row) {
                    // the data ends before the pixels do
                    return true;
                }
                in.p += row * h.rows;
            }
            if (in.get() != 'P') {
                return true;
            }
        }
        return false;
    }

    //! returns the size of a row, or a size that is larger than the rest of the data
    DLLLOCAL static uint64_t getPnmRow(uint64_t columns, unsigned channels, unsigned bytes, const PnmReader& in) {
        uint64_t rest = in.end - in.p;
        return columns > rest ? rest + 1 : columns * channels * bytes;
    }

    //! returns the position after a string that ends with a zero byte, or the end
    DLLLOCAL static const unsigned char* afterString(const unsigned char* p, const unsigned char* end) {
        const void* zero = p == end ? nullptr : memchr(p, 0, end - p);
        return zero ? static_cast<const unsigned char*>(zero) + 1 : end;
    }
};

int checkMetadata(const void* data, size_t len, ImageMonitor& monitor, ExceptionSink* xsink) {
    MetadataCounter counter(monitor);
    if (counter.count(static_cast<const unsigned char*>(data), len)) {
        return 0;
    }
    if (monitor.check(xsink) || checkImageCount(counter.getPages(), xsink)) {
        return -1;
    }
    if (counter.noMemory()) {
        xsink->outOfMemory();
        return -1;
    }
    if (counter.hasTooManyParts()) {
        xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the image data has more than %d comments and profile "
            "segments (the metadata_parts limit; see MagickImage::getLimits())", IM_METADATA_PARTS);
        return -1;
    }
    if (counter.hasLoop()) {
        xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the MNG image data has a loop; loops are not read from data, "
            "as nothing limits how often they repeat it");
        return -1;
    }
    xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the text, the profiles and the other data beside the pixels in "
        "the image data are larger than %d bytes (the metadata limit; see MagickImage::getLimits())",
        IM_METADATA_LIMIT);
    return -1;
}

//! returns the limit that an error is about, or nullptr if it is about something else
static const char* getErrorLimit(ExceptionType severity, const char* description) {
    // the text is the tag of the error ("WidthOrHeightExceedsLimit") or, with ImageMagick's message files, its message
    std::string text;
    for (const char* p = description; p && *p; ++p) {
        if (!isspace(static_cast<unsigned char>(*p))) {
            text += static_cast<char>(tolower(static_cast<unsigned char>(*p)));
        }
    }
    static const struct {
        const char* text;
        const char* limit;
    } limits[] = {
        {"widthorheightexceedslimit", "width or height"},
        {"cacheresourcesexhausted", "memory, map or disk"},
        {"timelimitexceeded", "time"},
        {"listlengthexceedslimit", "list-length"},
    };
    for (const auto& i : limits) {
        if (text.find(i.text) != std::string::npos) {
            return i.limit;
        }
    }
    return severity == ResourceLimitError || severity == ResourceLimitFatalError ? "resource" : nullptr;
}

MagickSizeType getImageCountLimit() {
    // ImageMagick allows less than the limit
    MagickSizeType limit = GetMagickResourceLimit(ListLengthResource);
    return limit > 1 ? limit - 1 : 1;
}

int checkImageCount(MagickSizeType count, ExceptionSink* xsink) {
    MagickSizeType limit = getImageCountLimit();
    if (count <= limit) {
        return 0;
    }
    xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the image data has more than %llu images (the list-length limit; "
        "see MagickImage::getLimits())", static_cast<unsigned long long>(limit));
    return -1;
}

//! raises an exception for an error with the given text
static void raiseMagickError(ExceptionType severity, const char* context, const char* description,
        ExceptionSink* xsink) {
    const char* limit = getErrorLimit(severity, description);
    if (limit) {
        xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "%s: %s (the %s limit; see MagickImage::getLimits())",
            context, description, limit);
    } else {
        xsink->raiseException("IMAGEMAGICK-ERROR", "%s: %s", context, description);
    }
}

bool checkMagickError(ExceptionInfo* ex, const char* context, ExceptionSink* xsink) {
    if (ex->severity == UndefinedException) {
        return false;
    }
    // the text has the form of that of MagickGetException()
    std::string text;
    if (ex->reason) {
        text = GetLocaleExceptionMessage(ex->severity, ex->reason);
    }
    if (ex->description) {
        text += " (";
        text += GetLocaleExceptionMessage(ex->severity, ex->description);
        text += ")";
    }
    raiseMagickError(ex->severity, context, text.c_str(), xsink);
    ClearMagickException(ex);
    return true;
}

bool checkMagickError(MagickWand* wand, const char* context, ExceptionSink* xsink) {
    ExceptionType severity;
    char* description = MagickGetException(wand, &severity);
    bool rv = severity != UndefinedException;
    if (rv) {
        MagickClearException(wand);
        raiseMagickError(severity, context, description ? description : "", xsink);
    }
    if (description) {
        MagickRelinquishMemory(description);
    }
    return rv;
}

bool checkDrawingError(DrawingWand* wand, const char* context, ExceptionSink* xsink) {
    ExceptionType severity;
    char* description = DrawGetException(wand, &severity);
    if (severity != UndefinedException) {
        QoreStringNode* err = new QoreStringNode("IMAGEMAGICK-ERROR");
        QoreStringNode* desc = new QoreStringNodeMaker("%s: %s", context, description);
        MagickRelinquishMemory(description);
        ClearDrawingWand(wand);
        xsink->raiseException(err, desc);
        return true;
    }
    if (description) {
        MagickRelinquishMemory(description);
    }
    return false;
}

struct StringEnumEntry {
    const char* name;
    int value;
};

static int lookupEnum(const StringEnumEntry* table, size_t count, const char* str,
                      const char* type_name, ExceptionSink* xsink) {
    for (size_t i = 0; i < count; ++i) {
        if (!strcasecmp(table[i].name, str)) {
            return table[i].value;
        }
    }
    QoreStringNode* desc = new QoreStringNodeMaker("invalid %s '%s'; valid values: ", type_name, str);
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            desc->concat(", ");
        }
        desc->concat(table[i].name);
    }
    xsink->raiseException("IMAGEMAGICK-ERROR", desc);
    return -1;
}

static const char* reverseLookupEnum(const StringEnumEntry* table, size_t count, int value,
                                     const char* default_str = "Unknown") {
    for (size_t i = 0; i < count; ++i) {
        if (table[i].value == value) {
            return table[i].name;
        }
    }
    return default_str;
}

// Filter types
static const StringEnumEntry filter_types[] = {
    {"Undefined", UndefinedFilter},
    {"Point", PointFilter},
    {"Box", BoxFilter},
    {"Triangle", TriangleFilter},
    {"Hermite", HermiteFilter},
    {"Hann", HannFilter},
    {"Hamming", HammingFilter},
    {"Blackman", BlackmanFilter},
    {"Gaussian", GaussianFilter},
    {"Quadratic", QuadraticFilter},
    {"Cubic", CubicFilter},
    {"Catrom", CatromFilter},
    {"Mitchell", MitchellFilter},
    {"Jinc", JincFilter},
    {"Sinc", SincFilter},
    {"SincFast", SincFastFilter},
    {"Kaiser", KaiserFilter},
    {"Welch", WelchFilter},
    {"Parzen", ParzenFilter},
    {"Bohman", BohmanFilter},
    {"Bartlett", BartlettFilter},
    {"Lagrange", LagrangeFilter},
    {"Lanczos", LanczosFilter},
    {"LanczosSharp", LanczosSharpFilter},
    {"Lanczos2", Lanczos2Filter},
    {"Lanczos2Sharp", Lanczos2SharpFilter},
    {"Robidoux", RobidouxFilter},
    {"RobidouxSharp", RobidouxSharpFilter},
    {"Cosine", CosineFilter},
    {"Spline", SplineFilter},
    {"LanczosRadius", LanczosRadiusFilter},
    {"CubicSpline", CubicSplineFilter},
};
static const size_t filter_types_count = sizeof(filter_types) / sizeof(filter_types[0]);

FilterType stringToFilterType(const char* str, ExceptionSink* xsink) {
    int rv = lookupEnum(filter_types, filter_types_count, str, "filter type", xsink);
    return rv < 0 ? UndefinedFilter : static_cast<FilterType>(rv);
}

const char* filterTypeToString(FilterType ft) {
    return reverseLookupEnum(filter_types, filter_types_count, ft, "Undefined");
}

// Gravity types
static const StringEnumEntry gravity_types[] = {
    {"Undefined", UndefinedGravity},
    {"Forget", ForgetGravity},
    {"NorthWest", NorthWestGravity},
    {"North", NorthGravity},
    {"NorthEast", NorthEastGravity},
    {"West", WestGravity},
    {"Center", CenterGravity},
    {"East", EastGravity},
    {"SouthWest", SouthWestGravity},
    {"South", SouthGravity},
    {"SouthEast", SouthEastGravity},
};
static const size_t gravity_types_count = sizeof(gravity_types) / sizeof(gravity_types[0]);

GravityType stringToGravityType(const char* str, ExceptionSink* xsink) {
    int rv = lookupEnum(gravity_types, gravity_types_count, str, "gravity type", xsink);
    return rv < 0 ? UndefinedGravity : static_cast<GravityType>(rv);
}

const char* gravityTypeToString(GravityType gt) {
    return reverseLookupEnum(gravity_types, gravity_types_count, gt, "Undefined");
}

// Colorspace types
static const StringEnumEntry colorspace_types[] = {
    {"Undefined", UndefinedColorspace},
    {"CMY", CMYColorspace},
    {"CMYK", CMYKColorspace},
    {"Gray", GRAYColorspace},
    {"HCL", HCLColorspace},
    {"HCLp", HCLpColorspace},
    {"HSB", HSBColorspace},
    {"HSI", HSIColorspace},
    {"HSL", HSLColorspace},
    {"HSV", HSVColorspace},
    {"HWB", HWBColorspace},
    {"Lab", LabColorspace},
    {"LCH", LCHColorspace},
    {"LCHab", LCHabColorspace},
    {"LCHuv", LCHuvColorspace},
    {"Log", LogColorspace},
    {"LMS", LMSColorspace},
    {"Luv", LuvColorspace},
    {"OHTA", OHTAColorspace},
    {"Rec601YCbCr", Rec601YCbCrColorspace},
    {"Rec709YCbCr", Rec709YCbCrColorspace},
    {"RGB", RGBColorspace},
    {"scRGB", scRGBColorspace},
    {"sRGB", sRGBColorspace},
    {"Transparent", TransparentColorspace},
    {"xyY", xyYColorspace},
    {"XYZ", XYZColorspace},
    {"YCbCr", YCbCrColorspace},
    {"YCC", YCCColorspace},
    {"YDbDr", YDbDrColorspace},
    {"YIQ", YIQColorspace},
    {"YPbPr", YPbPrColorspace},
    {"YUV", YUVColorspace},
};
static const size_t colorspace_types_count = sizeof(colorspace_types) / sizeof(colorspace_types[0]);

ColorspaceType stringToColorspaceType(const char* str, ExceptionSink* xsink) {
    int rv = lookupEnum(colorspace_types, colorspace_types_count, str, "colorspace", xsink);
    return rv < 0 ? UndefinedColorspace : static_cast<ColorspaceType>(rv);
}

const char* colorspaceTypeToString(ColorspaceType cs) {
    return reverseLookupEnum(colorspace_types, colorspace_types_count, cs, "Undefined");
}

// Composite operators
static const StringEnumEntry composite_ops[] = {
    {"Undefined", UndefinedCompositeOp},
    {"Alpha", AlphaCompositeOp},
    {"Atop", AtopCompositeOp},
    {"Blend", BlendCompositeOp},
    {"Blur", BlurCompositeOp},
    {"Bumpmap", BumpmapCompositeOp},
    {"ChangeMask", ChangeMaskCompositeOp},
    {"Clear", ClearCompositeOp},
    {"ColorBurn", ColorBurnCompositeOp},
    {"ColorDodge", ColorDodgeCompositeOp},
    {"Colorize", ColorizeCompositeOp},
    {"CopyBlack", CopyBlackCompositeOp},
    {"CopyBlue", CopyBlueCompositeOp},
    {"Copy", CopyCompositeOp},
    {"CopyCyan", CopyCyanCompositeOp},
    {"CopyGreen", CopyGreenCompositeOp},
    {"CopyMagenta", CopyMagentaCompositeOp},
    {"CopyAlpha", CopyAlphaCompositeOp},
    {"CopyRed", CopyRedCompositeOp},
    {"CopyYellow", CopyYellowCompositeOp},
    {"Darken", DarkenCompositeOp},
    {"DarkenIntensity", DarkenIntensityCompositeOp},
    {"Difference", DifferenceCompositeOp},
    {"Displace", DisplaceCompositeOp},
    {"Dissolve", DissolveCompositeOp},
    {"Distort", DistortCompositeOp},
    {"DivideDst", DivideDstCompositeOp},
    {"DivideSrc", DivideSrcCompositeOp},
    {"DstAtop", DstAtopCompositeOp},
    {"Dst", DstCompositeOp},
    {"DstIn", DstInCompositeOp},
    {"DstOut", DstOutCompositeOp},
    {"DstOver", DstOverCompositeOp},
    {"Exclusion", ExclusionCompositeOp},
    {"HardLight", HardLightCompositeOp},
    {"HardMix", HardMixCompositeOp},
    {"Hue", HueCompositeOp},
    {"In", InCompositeOp},
    {"Intensity", IntensityCompositeOp},
    {"Lighten", LightenCompositeOp},
    {"LightenIntensity", LightenIntensityCompositeOp},
    {"LinearBurn", LinearBurnCompositeOp},
    {"LinearDodge", LinearDodgeCompositeOp},
    {"LinearLight", LinearLightCompositeOp},
    {"Luminize", LuminizeCompositeOp},
    {"Mathematics", MathematicsCompositeOp},
    {"MinusDst", MinusDstCompositeOp},
    {"MinusSrc", MinusSrcCompositeOp},
    {"Modulate", ModulateCompositeOp},
    {"ModulusAdd", ModulusAddCompositeOp},
    {"ModulusSubtract", ModulusSubtractCompositeOp},
    {"Multiply", MultiplyCompositeOp},
    {"No", NoCompositeOp},
    {"Out", OutCompositeOp},
    {"Over", OverCompositeOp},
    {"Overlay", OverlayCompositeOp},
    {"PegtopLight", PegtopLightCompositeOp},
    {"PinLight", PinLightCompositeOp},
    {"Plus", PlusCompositeOp},
    {"Replace", ReplaceCompositeOp},
    {"Saturate", SaturateCompositeOp},
    {"Screen", ScreenCompositeOp},
    {"SoftLight", SoftLightCompositeOp},
    {"SrcAtop", SrcAtopCompositeOp},
    {"Src", SrcCompositeOp},
    {"SrcIn", SrcInCompositeOp},
    {"SrcOut", SrcOutCompositeOp},
    {"SrcOver", SrcOverCompositeOp},
    {"Threshold", ThresholdCompositeOp},
    {"VividLight", VividLightCompositeOp},
    {"Xor", XorCompositeOp},
};
static const size_t composite_ops_count = sizeof(composite_ops) / sizeof(composite_ops[0]);

CompositeOperator stringToCompositeOp(const char* str, ExceptionSink* xsink) {
    int rv = lookupEnum(composite_ops, composite_ops_count, str, "composite operator", xsink);
    return rv < 0 ? UndefinedCompositeOp : static_cast<CompositeOperator>(rv);
}

const char* compositeOpToString(CompositeOperator op) {
    return reverseLookupEnum(composite_ops, composite_ops_count, op, "Undefined");
}

// Noise types
static const StringEnumEntry noise_types[] = {
    {"Undefined", UndefinedNoise},
    {"Uniform", UniformNoise},
    {"Gaussian", GaussianNoise},
    {"MultiplicativeGaussian", MultiplicativeGaussianNoise},
    {"Impulse", ImpulseNoise},
    {"Laplacian", LaplacianNoise},
    {"Poisson", PoissonNoise},
    {"Random", RandomNoise},
};
static const size_t noise_types_count = sizeof(noise_types) / sizeof(noise_types[0]);

NoiseType stringToNoiseType(const char* str, ExceptionSink* xsink) {
    int rv = lookupEnum(noise_types, noise_types_count, str, "noise type", xsink);
    return rv < 0 ? UndefinedNoise : static_cast<NoiseType>(rv);
}

const char* noiseTypeToString(NoiseType nt) {
    return reverseLookupEnum(noise_types, noise_types_count, nt, "Undefined");
}

const char* imageTypeToString(ImageType it) {
    switch (it) {
        case UndefinedType: return "Undefined";
        case BilevelType: return "Bilevel";
        case GrayscaleType: return "Grayscale";
        case GrayscaleAlphaType: return "GrayscaleAlpha";
        case PaletteType: return "Palette";
        case PaletteAlphaType: return "PaletteAlpha";
        case TrueColorType: return "TrueColor";
        case TrueColorAlphaType: return "TrueColorAlpha";
        case ColorSeparationType: return "ColorSeparation";
        case ColorSeparationAlphaType: return "ColorSeparationAlpha";
        case OptimizeType: return "Optimize";
        case PaletteBilevelAlphaType: return "PaletteBilevelAlpha";
        default: return "Unknown";
    }
}

QoreStringNode* getPixelColor(PixelWand* pw) {
    char* color = PixelGetColorAsNormalizedString(pw);
    QoreStringNode* rv = new QoreStringNode(color);
    MagickRelinquishMemory(color);
    return rv;
}

//! returns true if the string has a character that ends a quoted name in an ImageMagick drawing script
static bool hasScriptBreak(const char* name) {
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; ++p) {
        if (*p == '\'' || *p == '\\' || *p < 0x20 || *p == 0x7f) {
            return true;
        }
    }
    return false;
}

int checkFontName(const char* font, const char* what, ExceptionSink* xsink) {
    if (font && hasScriptBreak(font)) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "invalid %s: it contains a quote, a backslash or a control "
            "character", what);
        return -1;
    }
    return 0;
}

bool callerRestricts(int64 domain, bool always) {
#ifdef QORE_HAVE_CALLER_AMBIENT_PREDICATES
    // a method of a lent object runs with what the object lends: the code that it was lent to counts
    return qore_caller_lent_to_restricts_domain(domain);
#else
    return always && qore_caller_restricts_domain(domain);
#endif
}

int checkCallerPath(const char* path, ExceptionSink* xsink) {
    if (callerRestricts(QDOM_FILESYSTEM, false)) {
        xsink->raiseException("PERMISSION-DENIED", "file '%s' cannot be used: the calling code (also the code that a "
            "host-created object was lent to) is restricted from the FILESYSTEM functional domain", path);
        return -1;
    }
    return 0;
}

bool haveFreetype() {
    // the built-in delegate libraries, as "magick -version" lists them
    const char* d = GetMagickDelegates();
    if (!d) {
        return false;
    }
    for (const char* p = d; (p = strstr(p, "freetype")); p += 8) {
        if ((p == d || p[-1] == ' ') && (!p[8] || p[8] == ' ')) {
            return true;
        }
    }
    return false;
}

int checkFontRenderer(const char* font, bool text, bool untrusted, ExceptionSink* xsink) {
    // ImageMagick renders a font that starts with "^" with Ghostscript (a PostScript program that it decodes), one
    // that starts with "-" with an X server, and all text with Ghostscript if it was built without FreeType
    // (module-imagemagick#13)
    bool delegate_font = font && (font[0] == '^' || font[0] == '-');
    if (!delegate_font && (!text || haveFreetype())) {
        return 0;
    }
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (!callerRestrictsFormats(static_cast<bool>(smh))) {
        if (!untrusted) {
            return 0;
        }
        if (delegate_font) {
            xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "font '%s' cannot be used on an image from an untrusted "
                "source: it would be rendered by another program; use the name of a registered font (see "
                "MagickImage::queryFonts()) or a font file", font);
        } else {
            xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "text cannot be drawn on an image from an untrusted "
                "source: ImageMagick was built without FreeType, so another program would render it");
        }
        return -1;
    }
    if (delegate_font) {
        xsink->raiseException("PERMISSION-DENIED", "font '%s' cannot be used: ImageMagick renders a font whose "
            "name starts with '^' with Ghostscript and one whose name starts with '-' with an X server, and the "
            "calling code (also the code that a host-created object was lent to) is restricted from the "
            "FILESYSTEM, NETWORK, EXTERNAL_PROCESS or PROCESS_CONTROL functional domain, or a sandbox governs "
            "it", font);
    } else {
        xsink->raiseException("PERMISSION-DENIED", "text cannot be rendered: ImageMagick was built without "
            "FreeType and renders text with Ghostscript, and the calling code (also the code that a host-created "
            "object was lent to) is restricted from the FILESYSTEM, NETWORK, EXTERNAL_PROCESS or PROCESS_CONTROL "
            "functional domain, or a sandbox governs it");
    }
    return -1;
}

int checkFontAccess(const char*& font, ExceptionSink* xsink) {
    if (!font || !font[0]) {
        return 0;
    }
    if (checkFontName(font, "font", xsink)) {
        return -1;
    }
    if (checkFontRenderer(font, false, false, xsink)) {
        return -1;
    }
    // ImageMagick reads a font that names an existing file (before it looks the name up among the registered
    // fonts), and "@" introduces a file: such a font is the calling code's input
    bool path = font[0] == '@' || font[0] == '~' || strchr(font, '/') || strchr(font, '\\');
    // the options of a module's own Program do not decide (module-imagemagick#8); the code that a host-created object
    // was lent to does (module-imagemagick#10)
    bool restricted = callerRestricts(QDOM_FILESYSTEM, true);
    if (path && restricted) {
        xsink->raiseException("PERMISSION-DENIED", "font '%s' names a file, which cannot be used: the calling code "
            "(also the code that a host-created object was lent to) is restricted from the FILESYSTEM functional "
            "domain", font);
        return -1;
    }
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    if (path) {
        return smh && !smh->checkFilesystemAccess(font[0] == '@' ? font + 1 : font, QSEC_READ, xsink) ? -1 : 0;
    }
    if (!restricted && smh) {
        ExceptionSink denied;
        restricted = !smh->checkFilesystemAccess(font, QSEC_READ, &denied);
        denied.clear();
    }
    if (!restricted) {
        return 0;
    }
    // a name without a path, from code that may not read a file with this name: it is only looked up among the
    // registered fonts, whether or not there is such a file; ImageMagick uses its default font for a name that is not
    // registered
    ExceptionInfoHolder ex;
    if (!ex.get()) {
        xsink->outOfMemory();
        return -1;
    }
    const TypeInfo* ti = GetTypeInfo(font, ex.get());
    struct stat st;
    if (!ti) {
        font = "";
    } else if (!stat(font, &st)) {
        // the registered font's own file, as ImageMagick would read the other one. A path cannot say which of several
        // fonts in the file is meant, so this is the first one
        font = ti->glyphs ? ti->glyphs : "";
    }
    return 0;
}

int checkMagickFileName(const char* path, FormatRule rule, ExceptionSink* xsink) {
    // a coder prefix ("png:file"), a list file ("@file") and a scene or size suffix ("file[0]") make ImageMagick
    // open another file than the one that the policy checks; "%" in a name that is written is replaced with image
    // properties and the scene number (InterpretImageFilename()); one-letter coders exist (such as "r:"), so a
    // one-letter prefix is a drive only on Windows (module-imagemagick#13)
    const char* p = path;
    while (*p && (isalnum(static_cast<unsigned char>(*p)) || *p == '-' || *p == '_')) {
        ++p;
    }
#ifdef _WIN32
    bool prefix = *p == ':' && (p - path) > 1;
#else
    bool prefix = *p == ':' && p != path;
#endif
    size_t len = strlen(path);
    // "-" is standard input or output, and a name that starts with "|" is a command if ImageMagick was built with pipes
    if (prefix || path[0] == '@' || path[0] == '|' || !strcmp(path, "-") || (len && path[len - 1] == ']')
        || strchr(path, '%')) {
        if (rule == FR_IMAGE) {
            xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "file name '%s' cannot be used for an image from an "
                "untrusted source: ImageMagick would interpret its coder prefix, list file, command, suffix or '%%' "
                "escape; use a name without them and set the format of the image", path);
            return -1;
        }
        xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "file name '%s' cannot be used by code that a sandbox "
            "governs or that is restricted from the FILESYSTEM, NETWORK, EXTERNAL_PROCESS or PROCESS_CONTROL "
            "functional domain: ImageMagick would interpret its coder prefix, list file, command, suffix or '%%' escape",
            path);
        return -1;
    }
    return 0;
}

bool callerRestrictsFormats(bool sandboxed) {
    // the options of a module's own Program do not decide; the code that a host-created object was lent to does
    return sandboxed || callerRestricts(IM_DECODE_RESTRICTED_DOMAINS, true);
}

//! returns true if the name is in the list (case-insensitive)
static bool inList(const char* name, const char* const* list, size_t count) {
    if (!name || !*name) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!strcasecmp(list[i], name)) {
            return true;
        }
    }
    return false;
}

//! returns true if the name is a valid format name: an explicit format with other characters is not looked up
static bool isFormatName(const char* name) {
    if (!name || !*name) {
        return false;
    }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; ++p) {
        if (!isalnum(*p) && *p != '-' && *p != '_') {
            return false;
        }
    }
    return true;
}

bool isKnownFormat(const char* format) {
    if (!isFormatName(format)) {
        return false;
    }
    ExceptionInfoHolder ex;
    const MagickInfo* mi = ex.get() ? GetMagickInfo(format, ex.get()) : nullptr;
    return mi && mi->name;
}

bool isHeifFormat(const char* magick) {
    static const char* const formats[] = {"HEIC", "HEIF", "AVIF", "AVCI"};
    return inList(magick, formats, sizeof(formats) / sizeof(formats[0]));
}

std::string getDecodeFormat(const void* data, size_t len, const char* format, const char* path) {
    assert(data && len);
    ExceptionInfoHolder ex;
    if (!ex.get()) {
        return std::string();
    }
    // an explicit format that ImageMagick knows is used as it is (MagickSetFormat() ignores one that it does not
    // know, and ImageMagick then detects the format)
    if (isFormatName(format)) {
        const MagickInfo* mi = GetMagickInfo(format, ex.get());
        if (mi && mi->name) {
            return mi->name;
        }
    }
    // the format is detected as ImageMagick detects it when it decodes the data (BlobToImage(), ReadImage()): from
    // the file name's extension, then from the data's magic bytes, which take precedence unless the extension names
    // an explicit format
    ImageInfoHolder info;
    if (!info.get()) {
        return std::string();
    }
    if (path) {
        CopyMagickString(info->filename, path, MagickPathExtent);
    }
    // the data is detected in memory; ImageMagick never opens the file again
    SetImageInfoBlob(info.get(), data, len);
    SetImageInfo(info.get(), 0, ex.get());
    return info->magick;
}

// the formats that are decoded for restricted code; for each of them, the decoder is known to read no other files, to
// decode no data in a format that it detects, and to be bounded by the module's limits (see checkMetadata())
static const char* const decode_formats[] = {
    "PNG", "PNG00", "PNG8", "PNG24", "PNG32", "PNG48", "PNG64",
    "JPEG", "JPG", "JPE", "JPS", "PJPEG",
    "GIF", "GIF87",
    "WEBP",
    "TIFF", "TIF", "TIFF64", "PTIF",
    "BMP", "BMP2", "BMP3",
    "ICO", "ICON", "ICN", "CUR",
    "HEIC", "HEIF", "AVIF",
    "PNM", "PBM", "PGM", "PPM", "PAM", "PFM", "PHM",
    "TGA", "ICB", "VDA", "VST",
};

//! returns true if a delegate (an external program) is configured for the coder's own decoding
/** Coders such as PS, PDF, XPS, PCL, SVG, DNG and VIDEO run the delegates named \c "<coder>:<variant>"
*/
static bool hasDecodeDelegate(const char* name, ExceptionInfo* ex) {
    if (!name || !*name) {
        return false;
    }
    static const char* const variants[] = {"decode", "alpha", "cmyk", "color", "gray", "mono"};
    std::string lname(name);
    for (char& c : lname) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    for (const char* v : variants) {
        std::string d = lname + ":" + v;
        if (GetDelegateInfo(d.c_str(), nullptr, ex)) {
            return true;
        }
    }
    return false;
}

int checkDecodeFormat(const char* magick, FormatRule rule, ExceptionSink* xsink) {
    if (!magick || !*magick) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "the format of the image data cannot be determined");
        return -1;
    }
    ExceptionInfoHolder ex;
    if (!ex.get()) {
        xsink->outOfMemory();
        return -1;
    }
    const MagickInfo* mi = GetMagickInfo(magick, ex.get());
    const char* module = mi ? GetMagickModuleName(mi) : nullptr;
    const char* why = nullptr;
    if (!mi || !GetImageDecoder(mi)) {
        why = "ImageMagick has no decoder of its own for this format and decodes it with an external program (a "
            "delegate)";
    } else if (!inList(magick, decode_formats, sizeof(decode_formats) / sizeof(decode_formats[0]))) {
        why = "only data in the formats PNG, JPEG, GIF, WEBP, TIFF, BMP, ICO, HEIC, AVIF, PNM and TGA is decoded for "
            "such code";
    } else if (hasDecodeDelegate(magick, ex.get()) || hasDecodeDelegate(module, ex.get())) {
        why = "ImageMagick decodes data in this format with an external program (a delegate)";
    }
    if (!why) {
        return 0;
    }
    if (rule == FR_IMAGE) {
        xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "image data in format '%s' is not decoded from an untrusted "
            "source: only the formats PNG, JPEG, GIF, WEBP, TIFF, BMP, ICO, HEIC, AVIF, PNM and TGA are, if "
            "ImageMagick decodes them itself; convert the image to one of them, for example PNG, before it is used "
            "here", magick);
        return -1;
    }
    xsink->raiseException("PERMISSION-DENIED", "image data in format '%s' cannot be decoded for the calling code: "
        "%s, and the calling code (also the code that a host-created object was lent to) is restricted from the "
        "FILESYSTEM, NETWORK, EXTERNAL_PROCESS or PROCESS_CONTROL functional domain, or a sandbox governs it",
        magick, why);
    return -1;
}

// the formats that are written for restricted code and for images from untrusted sources; for each of them, the encoder
// is known to write one file, to read none, and to run no program
// NOTE: this holds with the options that the module's methods can set: a method for "partition" interlacing (one file
// for each channel) or for an option that names a file must refuse it for such code and images
static const char* const encode_formats[] = {
    "PNG", "PNG00", "PNG8", "PNG24", "PNG32", "PNG48", "PNG64",
    "JPEG", "JPG", "JPE", "JPS", "PJPEG",
    "GIF", "GIF87",
    "WEBP",
    "TIFF", "TIF", "TIFF64", "PTIF",
    "BMP", "BMP2", "BMP3",
    "ICO", "ICON", "ICN", "CUR",
    "HEIC", "HEIF", "AVIF",
    "JXL",
    "JP2", "J2K", "J2C", "JPC", "JPM",
    "PNM", "PBM", "PGM", "PPM", "PAM", "PFM", "PHM",
    "TGA", "ICB", "VDA", "VST",
    "PDF", "PS", "PS2", "PS3", "EPS", "EPS2", "EPS3",
    "PSD", "PSB",
    "EXR", "DPX", "CIN", "HDR", "FITS", "FTS", "DDS",
    "PCX", "DCX", "SGI", "SUN", "RAS", "WBMP", "PICT", "PCT", "XBM", "XPM", "QOI", "FARBFELD", "FF",
    "RGB", "RGBA", "BGR", "BGRA", "CMYK", "CMYKA", "GRAY", "GRAYA", "YUV",
    "JBIG", "JBG", "BIE", "JNG", "MNG",
    "MIFF",
};

int checkEncodeFormat(const char* magick, const char* what, FormatRule rule, ExceptionSink* xsink) {
    if (!magick || !*magick) {
        return 0;
    }
    ExceptionInfoHolder ex;
    if (!ex.get()) {
        xsink->outOfMemory();
        return -1;
    }
    const MagickInfo* mi = isFormatName(magick) ? GetMagickInfo(magick, ex.get()) : nullptr;
    if (mi && GetImageEncoder(mi)) {
        if (inList(magick, encode_formats, sizeof(encode_formats) / sizeof(encode_formats[0]))) {
            return 1;
        }
    } else if (!GetDelegateInfo(nullptr, magick, ex.get()) && !GetDelegateInfo("*", magick, ex.get())) {
        if (!mi) {
            return 0;
        }
        // ImageMagick would look for another format: in the file name's extension, then in the image (WriteImage())
        xsink->raiseException("IMAGEMAGICK-ERROR", "there is no encode delegate for format '%s', which is that of "
            "%s: ImageMagick can only read this format", magick, what);
        return -1;
    }
    if (rule == FR_IMAGE) {
        xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "an image from an untrusted source is not written in format "
            "'%s', which is that of %s: only the formats are used that ImageMagick writes itself and to one file, for "
            "example PNG, JPEG or WEBP", magick, what);
        return -1;
    }
    xsink->raiseException("PERMISSION-DENIED", "images are not written in format '%s', which is that of %s, for the "
        "calling code: only the formats are used that ImageMagick writes itself and to one file, for example PNG, JPEG "
        "or WEBP, as the calling code (also the code that a host-created object was lent to) is restricted from the "
        "FILESYSTEM, NETWORK, EXTERNAL_PROCESS or PROCESS_CONTROL functional domain, or a sandbox governs it", magick,
        what);
    return -1;
}

//! refuses a file that is larger than the memory limit; returns -1 if an exception was raised
static int checkFileSize(const char* path, uint64_t size, ExceptionSink* xsink) {
    uint64_t max = GetMagickResourceLimit(MemoryResource);
    if (size <= max) {
        return 0;
    }
    xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "error reading image file '%s': it is larger than the memory "
        "limit of " QLLD " bytes (see MagickImage::getLimits())", path, static_cast<int64>(max));
    return -1;
}

int readRegularFile(const char* path, std::vector<unsigned char>& buf, ExceptionSink* xsink) {
    // ImageMagick's own path policy (policy.xml), which it applies when it opens a file itself
    if (IsRightsAuthorized(PathPolicyDomain, ReadPolicyRights, path) == MagickFalse) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "error reading image file '%s': the ImageMagick security "
            "policy does not allow the path", path);
        return -1;
    }
    // O_NONBLOCK: opening a FIFO does not wait for a writer
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        xsink->raiseErrnoException("IMAGEMAGICK-ERROR", errno, "error reading image file '%s'", path);
        return -1;
    }
    ON_BLOCK_EXIT(close, fd);
    struct stat st;
    if (fstat(fd, &st)) {
        xsink->raiseErrnoException("IMAGEMAGICK-ERROR", errno, "error reading image file '%s'", path);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "error reading image file '%s': it is not a regular file; "
            "restricted code, and images from untrusted sources, use only regular files", path);
        return -1;
    }
    if (checkFileSize(path, static_cast<uint64_t>(st.st_size), xsink)) {
        return -1;
    }
    try {
        buf.clear();
        buf.reserve(static_cast<size_t>(st.st_size));
        unsigned char chunk[65536];
        while (true) {
            if (qore_check_cancel(xsink, "reading image file")) {
                return -1;
            }
            ssize_t rc = read(fd, chunk, sizeof(chunk));
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                xsink->raiseErrnoException("IMAGEMAGICK-ERROR", errno, "error reading image file '%s'", path);
                return -1;
            }
            if (!rc) {
                break;
            }
            // the file can grow while it is read
            if (checkFileSize(path, buf.size() + static_cast<uint64_t>(rc), xsink)) {
                return -1;
            }
            buf.insert(buf.end(), chunk, chunk + rc);
        }
    } catch (std::bad_alloc&) {
        xsink->outOfMemory();
        return -1;
    }
    return 0;
}
