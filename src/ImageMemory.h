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

    @param pixels the number of pixels
    @param channels the number of channels of a pixel

    @return 0 if it fits, -1 if an exception was raised
*/
DLLLOCAL int checkImageMemory(double pixels, size_t channels, ExceptionSink* xsink);

//! Returns true if a sandbox with a memory limit governs the calling code
DLLLOCAL bool hasMemoryLimit();

//! Returns the memory for the images beside their pixels: the images themselves, their profiles and their properties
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
