/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ImageMemory.h memory of ImageMagick in sandboxes */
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

#ifndef _QORE_IMAGEMAGICK_IMAGEMEMORY_H
#define _QORE_IMAGEMAGICK_IMAGEMEMORY_H

#include "imagemagick-module.h"

class ImageMonitor;

//! Has ImageMagick allocate the memory for pixels with the module's functions; called before ImageMagick is initialized
/** This memory counts for the memory limit of the sandbox that governs the calling code, and stays counted until it is
    freed.  If it does not fit, the call is stopped with SANDBOX-MEMORY-LIMIT
*/
DLLLOCAL void setMemoryMethods();

//! Checks if a new image fits into the memory limit of the sandbox that governs the calling code, if there is one
/** ImageMagick would keep an image in files if it is above the module's own limits for memory, so this must be checked
    before.  Nothing is allocated

    @param bytes the size of the pixels

    @return 0 if it fits, -1 if an exception was raised
*/
DLLLOCAL int checkImageMemory(double bytes, ExceptionSink* xsink);

//! Returns true if a sandbox with a memory limit governs the calling code
DLLLOCAL bool hasMemoryLimit();

//! Returns the memory for the palette of an image
DLLLOCAL double getPaletteSize(const Image* image);

//! The size of the pixels of the images that an operation makes and keeps at the same time
/** Some operations make images that are larger than their result.  The sizes are those that ImageMagick calculates; no
    size is added that is not certain, so that nothing is refused that would fit
*/
class NewImages {
public:
    //! The images have the channels of the given image and those that the operation adds
    /** @param image the image that the operation is for; can be nullptr
        @param color true if a gray image gets colors
        @param alpha true if an image without an alpha channel gets one
    */
    DLLLOCAL NewImages(const Image* image, bool color = false, bool alpha = false);

    //! The images also have the channels that the given color needs
    DLLLOCAL NewImages(const Image* image, const PixelWand* background, bool alpha = false);

    //! Adds an image
    DLLLOCAL void add(double width, double height) {
        bytes += width * height * static_cast<double>(channels * sizeof(Quantum));
    }

    //! Adds an image with the channels that the image has now, if the new ones have more
    DLLLOCAL void addOld(double width, double height) {
        if (channels > old_channels) {
            bytes += width * height * static_cast<double>(old_channels * sizeof(Quantum));
        }
    }

    //! Adds an image of the same size, if it gets more channels
    DLLLOCAL void addConverted() {
        if (channels > old_channels) {
            add(columns, rows);
        }
    }

    //! Adds the images for a change of the size with a filter, as in ResizeImage()
    DLLLOCAL void addResized(double width, double height);

    //! The new images have a palette, whose index is a channel of its own
    DLLLOCAL void setPalette(const Image* image) {
        if (image && image->storage_class != PseudoClass) {
            ++channels;
        }
    }

    //! Adds other memory for each pixel of the image
    DLLLOCAL void addWork(size_t pixel_size) {
        bytes += columns * rows * static_cast<double>(pixel_size);
    }

    //! Sets the number of the channels beside the alpha channel
    DLLLOCAL void setColorChannels(size_t num) {
        channels = num + (alpha ? 1 : 0);
    }

    //! Returns the size in bytes
    DLLLOCAL double getSize() const {
        return bytes;
    }

    //! Checks if the images fit; returns 0 if they do, -1 if an exception was raised
    DLLLOCAL int check(ExceptionSink* xsink) const {
        return checkImageMemory(bytes, xsink);
    }

    //! The size of the image that the operation is for
    double columns = 0, rows = 0;

private:
    double bytes = 0;
    size_t old_channels = 1, channels = 1;
    bool alpha = false;

    DLLLOCAL void init(const Image* image, bool color, bool new_alpha);
};

//! Returns the memory for the images beside their pixels: the images, their palettes, profiles and properties
DLLLOCAL size_t getExtraMemory(const Image* images);

//! Memory of ImageMagick that is counted for the memory limit of the sandbox that governs the calling code
/** It is counted by a block of the same size that nothing writes to, so that the system does not need memory for it
*/
class ImageAccount {
public:
    DLLLOCAL ImageAccount() = default;

    DLLLOCAL ~ImageAccount() {
        q_sb_free(block);
    }

    ImageAccount(const ImageAccount&) = delete;
    ImageAccount& operator=(const ImageAccount&) = delete;

    //! Returns what is counted
    DLLLOCAL size_t get() const {
        return size;
    }

    //! Sets what is counted
    /** @return 0 for OK, -1 if an exception was raised; then the old size stays
    */
    DLLLOCAL int set(size_t bytes, ExceptionSink* xsink);

private:
    void* block = nullptr;
    size_t size = 0;
};

//! A call of ImageMagick: what it allocates belongs to the monitor's call
/** If a sandbox with a memory limit governs the calling code, ImageMagick uses no other threads for the call: many of
    its operations allocate the pixels of the result in the first thread that needs them, and only the memory that the
    calling thread allocates can be counted
*/
class ImageCall {
public:
    DLLLOCAL explicit ImageCall(ImageMonitor& monitor);
    DLLLOCAL ~ImageCall();

    ImageCall(const ImageCall&) = delete;
    ImageCall& operator=(const ImageCall&) = delete;

private:
    ImageMonitor* previous;
    //! the OpenMP setting of the thread to restore, or -1
    int levels = -1;
};

#endif // _QORE_IMAGEMAGICK_IMAGEMEMORY_H
