/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ImageMemory.cpp memory of ImageMagick in sandboxes */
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

#include "ImageMemory.h"
#include "ImageMagickHelper.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#ifdef _OPENMP
#include <omp.h>
#endif

// ImageMagick ends the process if it gets no memory for its own structures, so small blocks are never refused: the call
// is stopped instead
static constexpr size_t SmallBlock = 64 * 1024;

// about what an image needs beside its pixels (ImageMagick 7.1)
static constexpr size_t ImageSize = 16 * 1024;

// about what a property or a profile needs beside its text
static constexpr size_t EntrySize = 256;

// the call of this thread; ImageMagick's own threads have none, and nothing is counted for them
static thread_local ImageMonitor* current_call = nullptr;

ImageCall::ImageCall(ImageMonitor& monitor) : previous(current_call) {
    current_call = &monitor;
#ifdef _OPENMP
    if (hasMemoryLimit()) {
        levels = omp_get_max_active_levels();
        // this is only for this thread; parallel regions have one thread then
        omp_set_max_active_levels(0);
    }
#endif
}

ImageCall::~ImageCall() {
    current_call = previous;
#ifdef _OPENMP
    if (levels >= 0) {
        omp_set_max_active_levels(levels);
    }
#endif
}

// q_sb_malloc() ends the process if the system has no memory, so this is tried before
static bool can_allocate(size_t size) {
    // volatile: a compiler can remove an allocation that nothing uses
    void* volatile p = malloc(size);
    bool rv = p != nullptr;
    free(p);
    return rv;
}

static void* acquire(const size_t size, const size_t alignment) {
    // the start of the block is kept before the memory that is returned
    size_t extra = alignment + sizeof(void*);
    if (size > SIZE_MAX / 2 || !can_allocate(size + extra)) {
        return nullptr;
    }
    void* block = nullptr;
    if (current_call) {
        ExceptionSink xsink;
        block = q_sb_malloc(size + extra, &xsink);
        if (!block) {
            current_call->refuse(xsink);
            if (size > SmallBlock) {
                return nullptr;
            }
        }
    }
    if (!block && !(block = q_sb_malloc(size + extra, nullptr))) {
        return nullptr;
    }
    uintptr_t p = reinterpret_cast<uintptr_t>(block) + extra;
    p -= p % alignment;
    reinterpret_cast<void**>(p)[-1] = block;
    return reinterpret_cast<void*>(p);
}

static void relinquish(void* p) {
    if (p) {
        q_sb_free(static_cast<void**>(p)[-1]);
    }
}

void setMemoryMethods() {
    // memory that another library got from ImageMagick before could not be freed
    if (IsMagickCoreInstantiated() == MagickFalse) {
        SetMagickAlignedMemoryMethods(acquire, relinquish);
    }
}

bool hasMemoryLimit() {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::All);
    return smh && smh->getMemoryLimit() > 0;
}

int checkImageMemory(double bytes, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::All);
    int64 limit = smh ? smh->getMemoryLimit() : 0;
    if (limit <= 0 || bytes < 1) {
        return 0;
    }
    // also refuses a size that is not a number
    if (bytes <= static_cast<double>(limit) && can_allocate(static_cast<size_t>(bytes))) {
        ExceptionSink full;
        void* p = q_sb_malloc(static_cast<size_t>(bytes), &full);
        q_sb_free(p);
        if (p) {
            return 0;
        }
        full.clear();
    }
    xsink->raiseException("SANDBOX-MEMORY-LIMIT", "the pixels of the image need %.0f bytes, which is more than the "
        "sandbox memory limit of " QLLD " bytes allows (" QLLD " bytes are in use)", bytes, limit,
        smh->getMemoryUsage());
    return -1;
}

static bool isGray(const Image* image) {
    return image->colorspace == GRAYColorspace || image->colorspace == LinearGRAYColorspace;
}

NewImages::NewImages(const Image* image, bool color, bool alpha) {
    init(image, color, alpha);
}

NewImages::NewImages(const Image* image, const PixelWand* background, bool alpha) {
    PixelInfo c;
    GetPixelInfo(nullptr, &c);
    PixelGetMagickColor(background, &c);
    // a new image has the colorspace of its background
    init(image, image ? c.red != c.green || c.green != c.blue : c.colorspace != GRAYColorspace,
        alpha || c.alpha_trait != UndefinedPixelTrait);
    if (!image && c.colorspace == CMYKColorspace) {
        setColorChannels(4);
    }
}

void NewImages::init(const Image* image, bool color, bool new_alpha) {
    alpha = new_alpha;
    if (!image) {
        old_channels = channels = (color ? 3 : 1) + (alpha ? 1 : 0);
        return;
    }
    columns = static_cast<double>(image->columns);
    rows = static_cast<double>(image->rows);
    old_channels = channels = std::max(GetPixelChannels(image), size_t(1));
    if (color && isGray(image)) {
        channels += 2;
    }
    if (image->alpha_trait != UndefinedPixelTrait) {
        alpha = true;
    } else if (alpha) {
        ++channels;
    }
}

void NewImages::addResized(double width, double height) {
    if (width != columns || height != rows) {
        // the size is changed in one direction after the other
        if (width / columns > height / rows) {
            add(width, rows);
        } else {
            add(columns, height);
        }
    }
    add(width, height);
}

double getPaletteSize(const Image* image) {
    return image->storage_class == PseudoClass ? static_cast<double>(image->colors) * sizeof(PixelInfo) : 0;
}

size_t getExtraMemory(const Image* image) {
    size_t rv = ImageSize;
    if (!image) {
        return rv;
    }
    ExceptionInfoHolder ex;
    for (image = GetFirstImageInList(image); image; image = GetNextImageInList(image)) {
        rv += ImageSize + static_cast<size_t>(getPaletteSize(image));
        ResetImageProfileIterator(image);
        while (const char* name = GetNextImageProfile(image)) {
            const StringInfo* profile = GetImageProfile(image, name);
            rv += EntrySize + (profile ? GetStringInfoLength(profile) : 0);
        }
        ResetImagePropertyIterator(image);
        while (const char* name = GetNextImageProperty(image)) {
            const char* value = GetImageProperty(image, name, ex.get());
            rv += EntrySize + strlen(name) + (value ? strlen(value) : 0);
        }
    }
    return rv;
}

int ImageAccount::set(size_t bytes, ExceptionSink* xsink) {
    if (bytes > size && !can_allocate(bytes)) {
        xsink->raiseException("IMAGEMAGICK-LIMIT-ERROR", "the image needs " QLLD " bytes of memory beside its pixels, "
            "which the system does not have", static_cast<int64>(bytes));
        return -1;
    }
    void* p = q_sb_realloc(block, bytes, xsink);
    if (!p && bytes) {
        return -1;
    }
    block = p;
    size = bytes;
    return 0;
}
