/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file QoreMagickImage.cpp QoreMagickImage implementation */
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

#include "QoreMagickImage.h"

#include <climits>

void QoreMagickImage::rebindImageProgressMonitors() {
    if (!wand || MagickGetNumberImages(wand) == 0) {
        return;
    }
    ssize_t saved_idx = MagickGetIteratorIndex(wand);
    MagickResetIterator(wand);
    while (MagickNextImage(wand) != MagickFalse) {
        MagickSetImageProgressMonitor(wand, progressMonitor, this);
    }
    if (saved_idx >= 0) {
        MagickSetIteratorIndex(wand, saved_idx);
    } else {
        MagickResetIterator(wand);
    }
}

void QoreMagickImage::setupProgressMonitor() {
    if (wand) {
        MagickSetProgressMonitor(wand, progressMonitor, this);
        rebindImageProgressMonitors();
    }
}

MagickBooleanType QoreMagickImage::progressMonitor(const char* tag, const MagickOffsetType offset,
                                                    const MagickSizeType size, void* client_data) {
    QoreMagickImage* self = static_cast<QoreMagickImage*>(client_data);
    if (qore_check_cancel(nullptr, "image processing")) {
        self->interrupted.store(true, std::memory_order_release);
        return MagickFalse;  // Cancel the operation
    }
    return MagickTrue;
}

bool QoreMagickImage::checkInterrupted(ExceptionSink* xsink) {
    if (interrupted.load(std::memory_order_acquire)) {
        interrupted.store(false, std::memory_order_relaxed);
        // Clear the MagickWand exception set by the cancelled operation
        MagickClearException(wand);
        xsink->raiseException("PROGRAM-INTERRUPTED", "ImageMagick operation interrupted");
        return true;
    }
    return false;
}

//! returns a new wand with the data decoded for restricted calling code, or nullptr if an exception was raised
/** The format that ImageMagick would decode the data in is decided on the data first (getDecodeFormat()) and checked
    (checkDecodeFormat()), and the data is then decoded in that format: ImageMagick does not detect it again, so it
    decodes the bytes that were checked in the format that was checked (module-imagemagick#13)

    @param data the data
    @param len the size of the data
    @param format the explicit format, if any
    @param path the path of the file that the data was read from, if any; the images get it as their file name
    @param ping true to ping the data instead of decoding it
*/
static MagickWand* decodeForRestricted(const void* data, size_t len, const char* format, const char* path,
        bool ping, ExceptionSink* xsink) {
    if (!len) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "the image data is empty");
        return nullptr;
    }
    std::string magick = getDecodeFormat(data, len, format, path);
    if (checkDecodeFormat(magick.c_str(), xsink)) {
        return nullptr;
    }
    MagickWandHolder pw(NewMagickWand(), DestroyMagickWand);
    if (!pw) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "cannot allocate a wand to read the image data");
        return nullptr;
    }
    // the data is decoded in the format that was checked: BlobToImage() and PingBlob() read it with the format as a
    // prefix ("PNG:<name>"), which ImageMagick does not override with the format that it detects; it takes the prefix
    // as one only if no file with the whole name exists (GetPathComponent()), so the name is longer than a file name
    // can be: also when a file or directory named "PNG:" exists, and for the prefixes of the nested reads of coders
    // (such as BMP's "JPEG:<name>")
    MagickSetFilename(pw.get(), std::string(NAME_MAX + 32, 'x').c_str());
    if (MagickSetFormat(pw.get(), magick.c_str()) == MagickFalse) {
        if (!checkMagickError(pw.get(), "error setting the format of the image data", xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "error setting the format '%s' of the image data",
                magick.c_str());
        }
        return nullptr;
    }
    MagickBooleanType ok = ping ? MagickPingImageBlob(pw.get(), data, len) : MagickReadImageBlob(pw.get(), data, len);
    if (ok == MagickFalse) {
        const char* what = ping ? "error pinging image data" : "error reading image data";
        if (!checkMagickError(pw.get(), what, xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "%s", what);
        }
        return nullptr;
    }
    MagickSetFilename(pw.get(), "");
    // the images get the file's name, and the montage directory of MIFF data is removed: it names images that
    // ImageMagick reads with full file name syntax when the image is identified or written as JSON
    MagickResetIterator(pw.get());
    while (MagickNextImage(pw.get()) != MagickFalse) {
        MagickSetImageFilename(pw.get(), path ? path : "");
        Image* image = GetImageFromMagickWand(pw.get());
        if (image && image->directory) {
            image->directory = DestroyString(image->directory);
        }
    }
    MagickResetIterator(pw.get());
    return pw.release();
}

//! returns a new wand with the file decoded for restricted calling code, or nullptr if an exception was raised
/** The file is read into memory first, so its format is decided on the bytes that are decoded
*/
static MagickWand* readPathForRestricted(const char* path, bool ping, ExceptionSink* xsink) {
    std::vector<unsigned char> buf;
    if (readRegularFile(path, buf, xsink)) {
        return nullptr;
    }
    return decodeForRestricted(buf.data(), buf.size(), nullptr, path, ping, xsink);
}

//! returns the information of the image in the given wand
static QoreHashNode* makeImageInfo(MagickWand* pw, ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclImageInfo, xsink), xsink);
    h->setKeyValue("width", static_cast<int64>(MagickGetImageWidth(pw)), xsink);
    h->setKeyValue("height", static_cast<int64>(MagickGetImageHeight(pw)), xsink);
    char* fmt = MagickGetImageFormat(pw);
    h->setKeyValue("format", new QoreStringNode(fmt ? fmt : ""), xsink);
    if (fmt) {
        MagickRelinquishMemory(fmt);
    }
    h->setKeyValue("depth", static_cast<int64>(MagickGetImageDepth(pw)), xsink);
    h->setKeyValue("colorspace", new QoreStringNode(colorspaceTypeToString(MagickGetImageColorspace(pw))), xsink);
    h->setKeyValue("image_type", new QoreStringNode(imageTypeToString(MagickGetImageType(pw))), xsink);
    double x_res, y_res;
    MagickGetImageResolution(pw, &x_res, &y_res);
    ReferenceHolder<QoreHashNode> res_h(new QoreHashNode(hashdeclImageResolutionInfo, xsink), xsink);
    res_h->setKeyValue("x", x_res, xsink);
    res_h->setKeyValue("y", y_res, xsink);
    h->setKeyValue("resolution", res_h.release(), xsink);
    h->setKeyValue("compression_quality", static_cast<int64>(MagickGetImageCompressionQuality(pw)), xsink);
    h->setKeyValue("number_images", static_cast<int64>(MagickGetNumberImages(pw)), xsink);
    h->setKeyValue("colors", static_cast<int64>(MagickGetImageColors(pw)), xsink);
    char* sig = MagickGetImageSignature(pw);
    h->setKeyValue("signature", new QoreStringNode(sig ? sig : ""), xsink);
    if (sig) {
        MagickRelinquishMemory(sig);
    }
    return h.release();
}

//! checks a path that a method reads or writes; returns 0 if it can be used, -1 if an exception was raised
/** @param restricted set to true if the calling code is restricted from formats (callerRestrictsFormats())
*/
static int checkPath(const char* path, int access, bool& restricted, ExceptionSink* xsink) {
    // a path of the calling code (also of the code that a host-created object was lent to; module-imagemagick#10)
    if (checkCallerPath(path, xsink)) {
        return -1;
    }
    // the policy of the sandbox that governs the code that calls the method (module-imagemagick#11)
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    restricted = callerRestrictsFormats(static_cast<bool>(smh));
    // ImageMagick file name syntax selects a format or opens another file (module-imagemagick#13)
    if (restricted && checkMagickFileName(path, xsink)) {
        return -1;
    }
    if (smh && !smh->checkFilesystemAccess(path, access, xsink)) {
        return -1;
    }
    return 0;
}

//! returns true if the calling code is restricted from formats (callerRestrictsFormats())
static bool restrictedCaller() {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    return callerRestrictsFormats(static_cast<bool>(smh));
}

int QoreMagickImage::addImages(MagickWand* pw, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAddImage(wand, pw) == MagickFalse) {
        if (!checkMagickError(wand, "error adding the images read", xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "error adding the images read");
        }
        return -1;
    }
    rebindImageProgressMonitors();
    return 0;
}

//! returns the format that SetImageInfo() decides for an output file name and format
static std::string getOutputFormat(const char* magick, const char* path, size_t frames) {
    ImageInfoHolder info;
    ExceptionInfoHolder ex;
    if (!info.get() || !ex.get()) {
        return std::string();
    }
    if (magick) {
        CopyMagickString(info->magick, magick, MagickPathExtent);
    }
    if (path) {
        CopyMagickString(info->filename, path, MagickPathExtent);
    }
    SetImageInfo(info.get(), frames ? frames : 1, ex.get());
    return info->magick;
}

int QoreMagickImage::checkNoDirectory(ExceptionSink* xsink) {
    // a montage directory (read from MIFF data) names images that ImageMagick reads with full file name syntax when
    // the image is identified verbosely or written as JSON, YAML or INFO
    Image* image = GetImageFromMagickWand(wand);
    for (image = image ? GetFirstImageInList(image) : nullptr; image; image = GetNextImageInList(image)) {
        if (image->directory) {
            xsink->raiseException("PERMISSION-DENIED", "the image has a montage directory, which names other images "
                "that ImageMagick reads when it describes the image, and the calling code (also the code that a "
                "host-created object was lent to) is restricted from the FILESYSTEM, NETWORK, EXTERNAL_PROCESS or "
                "PROCESS_CONTROL functional domain, or a sandbox governs it");
            return -1;
        }
    }
    return 0;
}

int QoreMagickImage::checkOutputFormat(const char* path, bool all, ExceptionSink* xsink) {
    if (checkNoDirectory(xsink)) {
        return -1;
    }
    size_t frames = all ? MagickGetNumberImages(wand) : 1;
    // the format that ImageMagick writes in: the wand's format (set by an explicit read format; WriteImages() does
    // not use it), else the file name's; the file name's extension, which WriteImage() falls back to when the format
    // has no encoder (WriteImage(), WriteImages(), ImageToBlob())
    if (!all) {
        char* wf = MagickGetFormat(wand);
        std::string magick = getOutputFormat(wf, path, frames);
        if (wf) {
            MagickRelinquishMemory(wf);
        }
        if (checkEncodeFormat(magick.c_str(), xsink)) {
            return -1;
        }
    }
    if (path && checkEncodeFormat(getOutputFormat(nullptr, path, frames).c_str(), xsink)) {
        return -1;
    }
    // ImageMagick falls back to the format of an image whose output format has no encoder, and writes each image in
    // its own format if the file name and the wand give none
    Image* image = GetImageFromMagickWand(wand);
    if (image && all) {
        image = GetFirstImageInList(image);
    }
    for (; image; image = all ? GetNextImageInList(image) : nullptr) {
        if (checkEncodeFormat(image->magick, xsink)) {
            return -1;
        }
    }
    return 0;
}

QoreMagickImage::QoreMagickImage(const char* path, ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    bool restricted;
    if (checkPath(path, QSEC_READ, restricted, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "reading image file")) {
        return;
    }
    if (restricted) {
        // the format is decided on the file's data before it is decoded (module-imagemagick#13)
        MagickWandHolder pw(readPathForRestricted(path, false, xsink), DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    if (MagickReadImage(wand, path) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error reading image file", xsink);
        }
    }
}

QoreMagickImage::QoreMagickImage(const BinaryNode* data, ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    // Check for I/O interrupt before blob read operation
    if (qore_check_cancel(xsink, "reading image from binary data")) {
        return;
    }
    if (restrictedCaller()) {
        // the format is decided on the data before it is decoded (module-imagemagick#13)
        MagickWandHolder pw(decodeForRestricted(data->getPtr(), data->size(), nullptr, nullptr, false, xsink),
            DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    if (MagickReadImageBlob(wand, data->getPtr(), data->size()) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error reading image from binary data", xsink);
        }
    }
}

QoreMagickImage::QoreMagickImage(const BinaryNode* data, const char* format,
                                 ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    // Check for I/O interrupt before blob read operation
    if (qore_check_cancel(xsink, "reading image from binary data with format")) {
        return;
    }
    if (restrictedCaller()) {
        // a format that ImageMagick decodes with an external program or whose data names other files is refused
        // (module-imagemagick#8, #13)
        MagickWandHolder pw(decodeForRestricted(data->getPtr(), data->size(), format, nullptr, false, xsink),
            DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    MagickSetFormat(wand, format);
    if (MagickReadImageBlob(wand, data->getPtr(), data->size()) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error reading image from binary data with format", xsink);
        }
    }
}

QoreMagickImage::QoreMagickImage(size_t width, size_t height, const char* background,
                                 ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    PixelWandHelper pw(background);
    if (MagickNewImage(wand, width, height, pw) == MagickFalse) {
        checkMagickError(wand, "error creating new image", xsink);
    }
}

QoreMagickImage::QoreMagickImage(const QoreMagickImage& old,
                                 ExceptionSink* xsink) : wand(CloneMagickWand(old.wand)) {
    if (!wand) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "failed to clone MagickWand");
    } else {
        setupProgressMonitor();
    }
}

QoreMagickImage::~QoreMagickImage() {
    if (wand) {
        DestroyMagickWand(wand);
    }
}

// --- I/O ---

void QoreMagickImage::readFile(const char* path, ExceptionSink* xsink) {
    bool restricted;
    if (checkPath(path, QSEC_READ, restricted, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "reading image file")) {
        return;
    }
    if (restricted) {
        // the format is decided on the file's data before it is decoded (module-imagemagick#13)
        MagickWandHolder pw(readPathForRestricted(path, false, xsink), DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickReadImage(wand, path) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error reading image file", xsink);
        }
    }
}

void QoreMagickImage::readData(const BinaryNode* data, ExceptionSink* xsink) {
    // Check for I/O interrupt before blob read operation
    if (qore_check_cancel(xsink, "reading image from binary data")) {
        return;
    }
    if (restrictedCaller()) {
        // the format is decided on the data before it is decoded (module-imagemagick#13)
        MagickWandHolder pw(decodeForRestricted(data->getPtr(), data->size(), nullptr, nullptr, false, xsink),
            DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    // the data is decoded in a new wand and its images are added: a wand keeps the format of the data that it read
    // last, so data read into this wand after data in a format that names other files (such as MVG) would be decoded
    // in that format and read the files that it names (module-imagemagick#10)
    MagickWandHolder pw(NewMagickWand(), DestroyMagickWand);
    if (!pw) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "cannot allocate a wand to read the image data");
        return;
    }
    if (MagickReadImageBlob(pw.get(), data->getPtr(), data->size()) == MagickFalse) {
        if (!checkMagickError(pw.get(), "error reading image from binary data", xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "error reading image from binary data");
        }
        return;
    }
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAddImage(wand, pw.get()) == MagickFalse) {
        checkMagickError(wand, "error adding the images read from binary data", xsink);
    } else {
        rebindImageProgressMonitors();
    }
}

void QoreMagickImage::readDataWithFormat(const BinaryNode* data, const char* format,
                                         ExceptionSink* xsink) {
    // Check for I/O interrupt before blob read operation
    if (qore_check_cancel(xsink, "reading image from binary data with format")) {
        return;
    }
    if (restrictedCaller()) {
        // a format that ImageMagick decodes with an external program or whose data names other files is refused
        // (module-imagemagick#8, #13)
        MagickWandHolder pw(decodeForRestricted(data->getPtr(), data->size(), format, nullptr, false, xsink),
            DestroyMagickWand);
        if (pw) {
            addImages(pw.get(), xsink);
        }
        return;
    }
    QoreAutoRWWriteLocker al(rwlock);
    MagickSetFormat(wand, format);
    if (MagickReadImageBlob(wand, data->getPtr(), data->size()) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error reading image from binary data with format", xsink);
        }
    }
}

QoreHashNode* QoreMagickImage::pingFile(const char* path, ExceptionSink* xsink) {
    bool restricted;
    if (checkPath(path, QSEC_READ, restricted, xsink)) {
        return nullptr;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "pinging image file")) {
        return nullptr;
    }
    if (restricted) {
        // the format is decided on the file's data before it is pinged (module-imagemagick#13)
        MagickWandHolder pw(readPathForRestricted(path, true, xsink), DestroyMagickWand);
        return pw ? makeImageInfo(pw.get(), xsink) : nullptr;
    }
    QoreAutoRWWriteLocker al(rwlock);
    MagickWandHolder pw(NewMagickWand(), DestroyMagickWand);
    if (!pw) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "cannot allocate a wand to ping the image file");
        return nullptr;
    }
    if (MagickPingImage(pw.get(), path) == MagickFalse) {
        checkMagickError(pw.get(), "error pinging image file", xsink);
        return nullptr;
    }
    return makeImageInfo(pw.get(), xsink);
}

QoreHashNode* QoreMagickImage::pingData(const BinaryNode* data, ExceptionSink* xsink) {
    if (restrictedCaller()) {
        // the format is decided on the data before it is pinged (module-imagemagick#13)
        MagickWandHolder pw(decodeForRestricted(data->getPtr(), data->size(), nullptr, nullptr, true, xsink),
            DestroyMagickWand);
        return pw ? makeImageInfo(pw.get(), xsink) : nullptr;
    }
    QoreAutoRWWriteLocker al(rwlock);
    MagickWandHolder pw(NewMagickWand(), DestroyMagickWand);
    if (!pw) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "cannot allocate a wand to ping the image data");
        return nullptr;
    }
    if (MagickPingImageBlob(pw.get(), data->getPtr(), data->size()) == MagickFalse) {
        checkMagickError(pw.get(), "error pinging image data", xsink);
        return nullptr;
    }
    return makeImageInfo(pw.get(), xsink);
}

void QoreMagickImage::writeFile(const char* path, ExceptionSink* xsink) {
    bool restricted;
    if (checkPath(path, QSEC_WRITE | QSEC_CREATE, restricted, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "writing image file")) {
        return;
    }
    QoreAutoRWReadLocker al(rwlock);
    // an output format that ImageMagick writes with an external program (module-imagemagick#13)
    if (restricted && checkOutputFormat(path, false, xsink)) {
        return;
    }
    if (MagickWriteImage(wand, path) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error writing image file", xsink);
        }
    }
}

void QoreMagickImage::writeFiles(const char* path, bool adjoin, ExceptionSink* xsink) {
    bool restricted;
    if (checkPath(path, QSEC_WRITE | QSEC_CREATE, restricted, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "writing image files")) {
        return;
    }
    QoreAutoRWReadLocker al(rwlock);
    // an output format that ImageMagick writes with an external program (module-imagemagick#13)
    if (restricted && checkOutputFormat(path, true, xsink)) {
        return;
    }
    if (MagickWriteImages(wand, path, adjoin ? MagickTrue : MagickFalse) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error writing image files", xsink);
        }
    }
}

BinaryNode* QoreMagickImage::toData(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    // an output format that ImageMagick writes with an external program (module-imagemagick#13)
    if (restrictedCaller() && checkOutputFormat(nullptr, false, xsink)) {
        return nullptr;
    }
    size_t length;
    unsigned char* data = MagickGetImageBlob(wand, &length);
    if (!data) {
        checkMagickError(wand, "error getting image data", xsink);
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> rv(new BinaryNode());
    rv->append(data, length);
    MagickRelinquishMemory(data);
    return rv.release();
}

BinaryNode* QoreMagickImage::toDataWithFormat(const char* format, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    // Save current format
    char* old_format = MagickGetImageFormat(wand);
    MagickSetImageFormat(wand, format);
    size_t length;
    // an output format that ImageMagick writes with an external program (module-imagemagick#13)
    unsigned char* data = restrictedCaller() && checkOutputFormat(nullptr, false, xsink)
        ? nullptr
        : MagickGetImageBlob(wand, &length);
    // Restore format
    if (old_format) {
        MagickSetImageFormat(wand, old_format);
        MagickRelinquishMemory(old_format);
    }
    if (!data) {
        if (!*xsink) {
            checkMagickError(wand, "error getting image data in format", xsink);
        }
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> rv(new BinaryNode());
    rv->append(data, length);
    MagickRelinquishMemory(data);
    return rv.release();
}

// --- Info/Metadata ---

int64 QoreMagickImage::getWidth(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetImageWidth(wand));
}

int64 QoreMagickImage::getHeight(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetImageHeight(wand));
}

QoreStringNode* QoreMagickImage::getFormat(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    char* fmt = MagickGetImageFormat(wand);
    QoreStringNode* rv = new QoreStringNode(fmt ? fmt : "");
    if (fmt) {
        MagickRelinquishMemory(fmt);
    }
    return rv;
}

void QoreMagickImage::setFormat(const char* format, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageFormat(wand, format) == MagickFalse) {
        checkMagickError(wand, "error setting image format", xsink);
    }
}

int64 QoreMagickImage::getDepth(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetImageDepth(wand));
}

void QoreMagickImage::setDepth(int64 depth, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageDepth(wand, static_cast<size_t>(depth)) == MagickFalse) {
        checkMagickError(wand, "error setting image depth", xsink);
    }
}

QoreStringNode* QoreMagickImage::getColorspace(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return new QoreStringNode(colorspaceTypeToString(MagickGetImageColorspace(wand)));
}

void QoreMagickImage::setColorspace(const char* cs, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    ColorspaceType cst = stringToColorspaceType(cs, xsink);
    if (*xsink) {
        return;
    }
    if (MagickSetImageColorspace(wand, cst) == MagickFalse) {
        checkMagickError(wand, "error setting colorspace", xsink);
    }
}

QoreStringNode* QoreMagickImage::getImageType(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return new QoreStringNode(imageTypeToString(MagickGetImageType(wand)));
}

QoreHashNode* QoreMagickImage::getResolution(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    double x, y;
    MagickGetImageResolution(wand, &x, &y);
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclImageResolutionInfo, xsink), xsink);
    h->setKeyValue("x", x, xsink);
    h->setKeyValue("y", y, xsink);
    return h.release();
}

void QoreMagickImage::setResolution(double x, double y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageResolution(wand, x, y) == MagickFalse) {
        checkMagickError(wand, "error setting resolution", xsink);
    }
}

int64 QoreMagickImage::getCompressionQuality(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetImageCompressionQuality(wand));
}

void QoreMagickImage::setCompressionQuality(int64 quality, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageCompressionQuality(wand, static_cast<size_t>(quality)) == MagickFalse) {
        checkMagickError(wand, "error setting compression quality", xsink);
    }
}

QoreStringNode* QoreMagickImage::getSignature(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    char* sig = MagickGetImageSignature(wand);
    QoreStringNode* rv = new QoreStringNode(sig ? sig : "");
    if (sig) {
        MagickRelinquishMemory(sig);
    }
    return rv;
}

QoreStringNode* QoreMagickImage::identify(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    // the verbose identification reads the images of a montage directory (module-imagemagick#13)
    if (restrictedCaller() && checkNoDirectory(xsink)) {
        return nullptr;
    }
    char* id = MagickIdentifyImage(wand);
    QoreStringNode* rv = new QoreStringNode(id ? id : "");
    if (id) {
        MagickRelinquishMemory(id);
    }
    return rv;
}

int64 QoreMagickImage::getColors(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetImageColors(wand));
}

int64 QoreMagickImage::getNumberImages(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetNumberImages(wand));
}

QoreHashNode* QoreMagickImage::getInfo(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclImageInfo, xsink), xsink);
    h->setKeyValue("width", static_cast<int64>(MagickGetImageWidth(wand)), xsink);
    h->setKeyValue("height", static_cast<int64>(MagickGetImageHeight(wand)), xsink);
    char* fmt = MagickGetImageFormat(wand);
    h->setKeyValue("format", new QoreStringNode(fmt ? fmt : ""), xsink);
    if (fmt) {
        MagickRelinquishMemory(fmt);
    }
    h->setKeyValue("depth", static_cast<int64>(MagickGetImageDepth(wand)), xsink);
    h->setKeyValue("colorspace", new QoreStringNode(colorspaceTypeToString(MagickGetImageColorspace(wand))), xsink);
    h->setKeyValue("image_type", new QoreStringNode(imageTypeToString(MagickGetImageType(wand))), xsink);
    double x_res, y_res;
    MagickGetImageResolution(wand, &x_res, &y_res);
    ReferenceHolder<QoreHashNode> res_h(new QoreHashNode(hashdeclImageResolutionInfo, xsink), xsink);
    res_h->setKeyValue("x", x_res, xsink);
    res_h->setKeyValue("y", y_res, xsink);
    h->setKeyValue("resolution", res_h.release(), xsink);
    h->setKeyValue("compression_quality", static_cast<int64>(MagickGetImageCompressionQuality(wand)), xsink);
    h->setKeyValue("number_images", static_cast<int64>(MagickGetNumberImages(wand)), xsink);
    h->setKeyValue("colors", static_cast<int64>(MagickGetImageColors(wand)), xsink);
    char* sig = MagickGetImageSignature(wand);
    h->setKeyValue("signature", new QoreStringNode(sig ? sig : ""), xsink);
    if (sig) {
        MagickRelinquishMemory(sig);
    }
    return h.release();
}

// --- Properties/Profiles ---

QoreStringNode* QoreMagickImage::getProperty(const char* name, ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    char* value = MagickGetImageProperty(wand, name);
    if (!value) {
        return nullptr;
    }
    QoreStringNode* rv = new QoreStringNode(value);
    MagickRelinquishMemory(value);
    return rv;
}

QoreHashNode* QoreMagickImage::getProperties(const char* pattern, ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    size_t count;
    char** props = MagickGetImageProperties(wand, pattern, &count);
    if (!props) {
        return new QoreHashNode(autoTypeInfo);
    }
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
    for (size_t i = 0; i < count; ++i) {
        char* value = MagickGetImageProperty(wand, props[i]);
        h->setKeyValue(props[i], value ? new QoreStringNode(value) : QoreValue(), xsink);
        if (value) {
            MagickRelinquishMemory(value);
        }
        MagickRelinquishMemory(props[i]);
    }
    MagickRelinquishMemory(props);
    return h.release();
}

void QoreMagickImage::setProperty(const char* name, const char* value, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageProperty(wand, name, value) == MagickFalse) {
        checkMagickError(wand, "error setting image property", xsink);
    }
}

void QoreMagickImage::deleteProperty(const char* name, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickDeleteImageProperty(wand, name) == MagickFalse) {
        checkMagickError(wand, "error deleting image property", xsink);
    }
}

BinaryNode* QoreMagickImage::getProfile(const char* name, ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    size_t length;
    unsigned char* data = MagickGetImageProfile(wand, name, &length);
    if (!data) {
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> rv(new BinaryNode());
    rv->append(data, length);
    MagickRelinquishMemory(data);
    return rv.release();
}

void QoreMagickImage::setProfile(const char* name, const BinaryNode* data, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetImageProfile(wand, name, data->getPtr(), data->size()) == MagickFalse) {
        checkMagickError(wand, "error setting image profile", xsink);
    }
}

QoreListNode* QoreMagickImage::getProfileNames(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    size_t count;
    char** profiles = MagickGetImageProfiles(wand, "*", &count);
    if (!profiles) {
        return new QoreListNode(stringTypeInfo);
    }
    ReferenceHolder<QoreListNode> l(new QoreListNode(stringTypeInfo), xsink);
    for (size_t i = 0; i < count; ++i) {
        l->push(new QoreStringNode(profiles[i]), xsink);
        MagickRelinquishMemory(profiles[i]);
    }
    MagickRelinquishMemory(profiles);
    return l.release();
}

void QoreMagickImage::strip(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickStripImage(wand) == MagickFalse) {
        checkMagickError(wand, "error stripping image", xsink);
    }
}

// --- Resize ---

void QoreMagickImage::resize(int64 width, int64 height, const char* filter, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    FilterType ft = stringToFilterType(filter, xsink);
    if (*xsink) {
        return;
    }
    if (MagickResizeImage(wand, static_cast<size_t>(width), static_cast<size_t>(height), ft) == MagickFalse) {
        if (!checkInterrupted(xsink)) {
            checkMagickError(wand, "error resizing image", xsink);
        }
    } else {
        checkInterrupted(xsink);
    }
}

void QoreMagickImage::scale(int64 width, int64 height, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickScaleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)) == MagickFalse) {
        checkMagickError(wand, "error scaling image", xsink);
    }
}

void QoreMagickImage::thumbnail(int64 width, int64 height, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickThumbnailImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)) == MagickFalse) {
        checkMagickError(wand, "error creating thumbnail", xsink);
    }
}

void QoreMagickImage::adaptiveResize(int64 width, int64 height, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAdaptiveResizeImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)) == MagickFalse) {
        checkMagickError(wand, "error adaptive resizing image", xsink);
    }
}

void QoreMagickImage::sample(int64 width, int64 height, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSampleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)) == MagickFalse) {
        checkMagickError(wand, "error sampling image", xsink);
    }
}

void QoreMagickImage::resample(double x_res, double y_res, const char* filter, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    FilterType ft = stringToFilterType(filter, xsink);
    if (*xsink) {
        return;
    }
    if (MagickResampleImage(wand, x_res, y_res, ft) == MagickFalse) {
        checkMagickError(wand, "error resampling image", xsink);
    }
}

void QoreMagickImage::liquidRescale(int64 width, int64 height, double delta_x, double rigidity,
                                    ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickLiquidRescaleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                                 delta_x, rigidity) == MagickFalse) {
        checkMagickError(wand, "error liquid rescaling image", xsink);
    }
}

// --- Crop ---

void QoreMagickImage::crop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickCropImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                        static_cast<ssize_t>(x), static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error cropping image", xsink);
    }
}

void QoreMagickImage::trim(double fuzz, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickTrimImage(wand, fuzz) == MagickFalse) {
        checkMagickError(wand, "error trimming image", xsink);
    }
}

void QoreMagickImage::extent(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickExtentImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                          static_cast<ssize_t>(x), static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error extending image", xsink);
    }
}

void QoreMagickImage::chop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickChopImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                        static_cast<ssize_t>(x), static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error chopping image", xsink);
    }
}

void QoreMagickImage::shave(int64 columns, int64 rows, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickShaveImage(wand, static_cast<size_t>(columns), static_cast<size_t>(rows)) == MagickFalse) {
        checkMagickError(wand, "error shaving image", xsink);
    }
}

void QoreMagickImage::splice(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSpliceImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                          static_cast<ssize_t>(x), static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error splicing image", xsink);
    }
}

// --- Transform ---

void QoreMagickImage::rotate(double degrees, const char* background, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    PixelWandHelper pw(background);
    if (MagickRotateImage(wand, pw, degrees) == MagickFalse) {
        checkMagickError(wand, "error rotating image", xsink);
    }
}

void QoreMagickImage::flip(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickFlipImage(wand) == MagickFalse) {
        checkMagickError(wand, "error flipping image", xsink);
    }
}

void QoreMagickImage::flop(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickFlopImage(wand) == MagickFalse) {
        checkMagickError(wand, "error flopping image", xsink);
    }
}

void QoreMagickImage::transpose(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickTransposeImage(wand) == MagickFalse) {
        checkMagickError(wand, "error transposing image", xsink);
    }
}

void QoreMagickImage::transverse(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickTransverseImage(wand) == MagickFalse) {
        checkMagickError(wand, "error transversing image", xsink);
    }
}

void QoreMagickImage::shear(double x, double y, const char* background, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    PixelWandHelper pw(background);
    if (MagickShearImage(wand, pw, x, y) == MagickFalse) {
        checkMagickError(wand, "error shearing image", xsink);
    }
}

void QoreMagickImage::deskew(double threshold, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickDeskewImage(wand, threshold) == MagickFalse) {
        checkMagickError(wand, "error deskewing image", xsink);
    }
}

void QoreMagickImage::autoOrient(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAutoOrientImage(wand) == MagickFalse) {
        checkMagickError(wand, "error auto-orienting image", xsink);
    }
}

// --- Blur/Sharpen ---

void QoreMagickImage::blur(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickBlurImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error blurring image", xsink);
    }
}

void QoreMagickImage::gaussianBlur(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickGaussianBlurImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error gaussian blurring image", xsink);
    }
}

void QoreMagickImage::adaptiveBlur(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAdaptiveBlurImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error adaptive blurring image", xsink);
    }
}

void QoreMagickImage::sharpen(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSharpenImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error sharpening image", xsink);
    }
}

void QoreMagickImage::adaptiveSharpen(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAdaptiveSharpenImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error adaptive sharpening image", xsink);
    }
}

void QoreMagickImage::unsharpMask(double radius, double sigma, double gain, double threshold,
                                  ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickUnsharpMaskImage(wand, radius, sigma, gain, threshold) == MagickFalse) {
        checkMagickError(wand, "error unsharp masking image", xsink);
    }
}

void QoreMagickImage::motionBlur(double radius, double sigma, double angle, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickMotionBlurImage(wand, radius, sigma, angle) == MagickFalse) {
        checkMagickError(wand, "error motion blurring image", xsink);
    }
}

void QoreMagickImage::selectiveBlur(double radius, double sigma, double threshold,
                                    ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSelectiveBlurImage(wand, radius, sigma, threshold) == MagickFalse) {
        checkMagickError(wand, "error selective blurring image", xsink);
    }
}

void QoreMagickImage::rotationalBlur(double angle, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickRotationalBlurImage(wand, angle) == MagickFalse) {
        checkMagickError(wand, "error rotational blurring image", xsink);
    }
}

// --- Color ---

void QoreMagickImage::brightnessContrast(double brightness, double contrast, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickBrightnessContrastImage(wand, brightness, contrast) == MagickFalse) {
        checkMagickError(wand, "error adjusting brightness/contrast", xsink);
    }
}

void QoreMagickImage::gamma(double value, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickGammaImage(wand, value) == MagickFalse) {
        checkMagickError(wand, "error adjusting gamma", xsink);
    }
}

void QoreMagickImage::level(double black, double gamma_val, double white, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickLevelImage(wand, black, gamma_val, white) == MagickFalse) {
        checkMagickError(wand, "error adjusting levels", xsink);
    }
}

void QoreMagickImage::modulate(double brightness, double saturation, double hue,
                               ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickModulateImage(wand, brightness, saturation, hue) == MagickFalse) {
        checkMagickError(wand, "error modulating image", xsink);
    }
}

void QoreMagickImage::negate(bool gray_only, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickNegateImage(wand, gray_only ? MagickTrue : MagickFalse) == MagickFalse) {
        checkMagickError(wand, "error negating image", xsink);
    }
}

void QoreMagickImage::normalize(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickNormalizeImage(wand) == MagickFalse) {
        checkMagickError(wand, "error normalizing image", xsink);
    }
}

void QoreMagickImage::equalize(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickEqualizeImage(wand) == MagickFalse) {
        checkMagickError(wand, "error equalizing image", xsink);
    }
}

void QoreMagickImage::autoGamma(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAutoGammaImage(wand) == MagickFalse) {
        checkMagickError(wand, "error auto gamma", xsink);
    }
}

void QoreMagickImage::autoLevel(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickAutoLevelImage(wand) == MagickFalse) {
        checkMagickError(wand, "error auto level", xsink);
    }
}

void QoreMagickImage::sigmoidalContrast(bool sharpen_flag, double strength, double midpoint,
                                        ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSigmoidalContrastImage(wand, sharpen_flag ? MagickTrue : MagickFalse,
                                     strength, midpoint) == MagickFalse) {
        checkMagickError(wand, "error adjusting sigmoidal contrast", xsink);
    }
}

void QoreMagickImage::contrastStretch(double black, double white, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickContrastStretchImage(wand, black, white) == MagickFalse) {
        checkMagickError(wand, "error stretching contrast", xsink);
    }
}

void QoreMagickImage::linearStretch(double black, double white, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickLinearStretchImage(wand, black, white) == MagickFalse) {
        checkMagickError(wand, "error linear stretching", xsink);
    }
}

void QoreMagickImage::enhance(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickEnhanceImage(wand) == MagickFalse) {
        checkMagickError(wand, "error enhancing image", xsink);
    }
}

void QoreMagickImage::whiteBalance(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickWhiteBalanceImage(wand) == MagickFalse) {
        checkMagickError(wand, "error white balancing image", xsink);
    }
}

void QoreMagickImage::transformColorspace(const char* cs, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    ColorspaceType cst = stringToColorspaceType(cs, xsink);
    if (*xsink) {
        return;
    }
    if (MagickTransformImageColorspace(wand, cst) == MagickFalse) {
        checkMagickError(wand, "error transforming colorspace", xsink);
    }
}

// --- Effects ---

void QoreMagickImage::charcoal(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickCharcoalImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error applying charcoal effect", xsink);
    }
}

void QoreMagickImage::edge(double radius, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickEdgeImage(wand, radius) == MagickFalse) {
        checkMagickError(wand, "error applying edge effect", xsink);
    }
}

void QoreMagickImage::emboss(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickEmbossImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error applying emboss effect", xsink);
    }
}

void QoreMagickImage::oilPaint(double radius, double sigma, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickOilPaintImage(wand, radius, sigma) == MagickFalse) {
        checkMagickError(wand, "error applying oil paint effect", xsink);
    }
}

void QoreMagickImage::sketch(double radius, double sigma, double angle, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSketchImage(wand, radius, sigma, angle) == MagickFalse) {
        checkMagickError(wand, "error applying sketch effect", xsink);
    }
}

void QoreMagickImage::solarize(double threshold, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSolarizeImage(wand, threshold) == MagickFalse) {
        checkMagickError(wand, "error solarizing image", xsink);
    }
}

void QoreMagickImage::sepiaTone(double threshold, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSepiaToneImage(wand, threshold) == MagickFalse) {
        checkMagickError(wand, "error applying sepia tone", xsink);
    }
}

void QoreMagickImage::vignette(double radius, double sigma, int64 x, int64 y,
                               ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickVignetteImage(wand, radius, sigma, static_cast<ssize_t>(x),
                            static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error applying vignette", xsink);
    }
}

void QoreMagickImage::shadow(double alpha, double sigma, int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickShadowImage(wand, alpha, sigma, static_cast<ssize_t>(x),
                          static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error applying shadow", xsink);
    }
}

void QoreMagickImage::shade(bool gray, double azimuth, double elevation, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickShadeImage(wand, gray ? MagickTrue : MagickFalse, azimuth, elevation) == MagickFalse) {
        checkMagickError(wand, "error applying shade", xsink);
    }
}

void QoreMagickImage::wave(double amplitude, double wavelength, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickWaveImage(wand, amplitude, wavelength, BilinearInterpolatePixel) == MagickFalse) {
        checkMagickError(wand, "error applying wave", xsink);
    }
}

void QoreMagickImage::swirl(double degrees, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSwirlImage(wand, degrees, BilinearInterpolatePixel) == MagickFalse) {
        checkMagickError(wand, "error applying swirl", xsink);
    }
}

void QoreMagickImage::implode(double amount, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickImplodeImage(wand, amount, BilinearInterpolatePixel) == MagickFalse) {
        checkMagickError(wand, "error applying implode", xsink);
    }
}

void QoreMagickImage::despeckle(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickDespeckleImage(wand) == MagickFalse) {
        checkMagickError(wand, "error despeckling image", xsink);
    }
}

void QoreMagickImage::posterize(int64 levels, bool dither, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickPosterizeImage(wand, static_cast<size_t>(levels),
                             dither ? RiemersmaDitherMethod : NoDitherMethod) == MagickFalse) {
        checkMagickError(wand, "error posterizing image", xsink);
    }
}

void QoreMagickImage::threshold(double value, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickThresholdImage(wand, value) == MagickFalse) {
        checkMagickError(wand, "error thresholding image", xsink);
    }
}

void QoreMagickImage::addNoise(const char* noise_type, double attenuate, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    NoiseType nt = stringToNoiseType(noise_type, xsink);
    if (*xsink) {
        return;
    }
    if (MagickAddNoiseImage(wand, nt, attenuate) == MagickFalse) {
        checkMagickError(wand, "error adding noise", xsink);
    }
}

void QoreMagickImage::blueShift(double factor, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickBlueShiftImage(wand, factor) == MagickFalse) {
        checkMagickError(wand, "error blue shifting image", xsink);
    }
}

void QoreMagickImage::reduceNoise(double radius, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
#ifdef HAVE_MAGICK_REDUCE_NOISE_IMAGE
    if (MagickReduceNoiseImage(wand, radius) == MagickFalse) {
        checkMagickError(wand, "error reducing noise", xsink);
    }
#else
    // MagickReduceNoiseImage was removed in ImageMagick 7.1+; use MagickStatisticImage instead
    if (MagickStatisticImage(wand, NonpeakStatistic, static_cast<size_t>(radius),
                             static_cast<size_t>(radius)) == MagickFalse) {
        checkMagickError(wand, "error reducing noise", xsink);
    }
#endif
}

void QoreMagickImage::waveletDenoise(double threshold, double softness, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickWaveletDenoiseImage(wand, threshold, softness) == MagickFalse) {
        checkMagickError(wand, "error wavelet denoising", xsink);
    }
}

// --- Composite ---

void QoreMagickImage::composite(QoreMagickImage* source, const char* op, int64 x, int64 y,
                                ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    CompositeOperator cop = stringToCompositeOp(op, xsink);
    if (*xsink) {
        return;
    }
    if (MagickCompositeImage(wand, source->getWand(), cop, MagickTrue,
                             static_cast<ssize_t>(x), static_cast<ssize_t>(y)) == MagickFalse) {
        checkMagickError(wand, "error compositing image", xsink);
    }
}

void QoreMagickImage::compositeGravity(QoreMagickImage* source, const char* op,
                                       const char* gravity, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    CompositeOperator cop = stringToCompositeOp(op, xsink);
    if (*xsink) {
        return;
    }
    GravityType gt = stringToGravityType(gravity, xsink);
    if (*xsink) {
        return;
    }
    if (MagickCompositeImageGravity(wand, source->getWand(), cop, gt) == MagickFalse) {
        checkMagickError(wand, "error compositing image with gravity", xsink);
    }
}

// --- Drawing ---

void QoreMagickImage::annotate(const char* text, double x, double y, double angle,
                               const char* font, double font_size, const char* fill_color,
                               const char* stroke_color, ExceptionSink* xsink) {
    // a font file is the calling code's input: checked before anything is drawn; a font or text that ImageMagick
    // renders with Ghostscript or an X server is refused for restricted code (module-imagemagick#13)
    if (checkFontRenderer(font, true, xsink) || checkFontAccess(font, xsink)) {
        return;
    }
    QoreAutoRWWriteLocker al(rwlock);
    DrawingWand* dw = NewDrawingWand();
    if (font && font[0]) {
        DrawSetFont(dw, font);
    }
    if (font_size > 0) {
        DrawSetFontSize(dw, font_size);
    }
    if (fill_color && fill_color[0]) {
        PixelWandHelper pw(fill_color);
        DrawSetFillColor(dw, pw);
    }
    if (stroke_color && stroke_color[0]) {
        PixelWandHelper pw(stroke_color);
        DrawSetStrokeColor(dw, pw);
    }
    if (MagickAnnotateImage(wand, dw, x, y, angle, text) == MagickFalse) {
        checkMagickError(wand, "error annotating image", xsink);
    }
    DestroyDrawingWand(dw);
}

void QoreMagickImage::draw(DrawingWand* dw, ExceptionSink* xsink) {
    // the font of a drawing that the host created and gave to restricted code is checked when it is drawn too: a font
    // or text that ImageMagick renders with Ghostscript or an X server is refused for restricted code
    // (module-imagemagick#13)
    {
        char* font = DrawGetFont(dw);
        bool text = false;
        if (!haveFreetype()) {
            char* mvg = DrawGetVectorGraphics(dw);
            text = !mvg || strstr(mvg, "text");
            if (mvg) {
                MagickRelinquishMemory(mvg);
            }
        }
        int rc = checkFontRenderer(font, text, xsink);
        if (font) {
            MagickRelinquishMemory(font);
        }
        if (rc) {
            return;
        }
    }
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickDrawImage(wand, dw) == MagickFalse) {
        checkMagickError(wand, "error drawing on image", xsink);
    }
}

void QoreMagickImage::border(const char* color, int64 width, int64 height, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    PixelWandHelper pw(color);
    if (MagickBorderImage(wand, pw, static_cast<size_t>(width), static_cast<size_t>(height),
                          OverCompositeOp) == MagickFalse) {
        checkMagickError(wand, "error adding border", xsink);
    }
}

void QoreMagickImage::frame(const char* color, int64 width, int64 height, int64 inner_bevel,
                            int64 outer_bevel, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    PixelWandHelper pw(color);
    if (MagickFrameImage(wand, pw, static_cast<size_t>(width), static_cast<size_t>(height),
                         static_cast<ssize_t>(inner_bevel), static_cast<ssize_t>(outer_bevel),
                         OverCompositeOp) == MagickFalse) {
        checkMagickError(wand, "error adding frame", xsink);
    }
}

// --- Multi-image ---

bool QoreMagickImage::hasNextImage(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return MagickHasNextImage(wand) == MagickTrue;
}

bool QoreMagickImage::hasPreviousImage(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return MagickHasPreviousImage(wand) == MagickTrue;
}

bool QoreMagickImage::nextImage(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    return MagickNextImage(wand) == MagickTrue;
}

bool QoreMagickImage::previousImage(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    return MagickPreviousImage(wand) == MagickTrue;
}

void QoreMagickImage::setIteratorIndex(int64 index, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    if (MagickSetIteratorIndex(wand, static_cast<ssize_t>(index)) == MagickFalse) {
        checkMagickError(wand, "error setting iterator index", xsink);
    }
}

int64 QoreMagickImage::getIteratorIndex(ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    return static_cast<int64>(MagickGetIteratorIndex(wand));
}

void QoreMagickImage::resetIterator(ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    MagickResetIterator(wand);
}

// --- Pixel ---

QoreStringNode* QoreMagickImage::getPixelColor(int64 x, int64 y, ExceptionSink* xsink) {
    QoreAutoRWReadLocker al(rwlock);
    PixelWandHelper pw;
    if (MagickGetImagePixelColor(wand, static_cast<ssize_t>(x), static_cast<ssize_t>(y),
                                 pw) == MagickFalse) {
        checkMagickError(wand, "error getting pixel color", xsink);
        return nullptr;
    }
    return ::getPixelColor(pw);
}

void QoreMagickImage::setPixelColor(int64 x, int64 y, const char* color, ExceptionSink* xsink) {
    QoreAutoRWWriteLocker al(rwlock);
    PixelWandHelper pw(color);
    if (MagickSetImagePixelColor(wand, static_cast<ssize_t>(x), static_cast<ssize_t>(y),
                                 pw) == MagickFalse) {
        checkMagickError(wand, "error setting pixel color", xsink);
    }
}
