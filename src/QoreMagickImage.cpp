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

#include <sys/stat.h>
#include <climits>
#include <cmath>

//! the lock of an image for one call, whose time starts when the lock is held
/** An image handles one call at a time: its images report their progress to one monitor, so the time of one call must
    not start again with another one, and ImageMagick's wands cannot be used by two threads at the same time
*/
class ImageCallLocker {
public:
    DLLLOCAL ImageCallLocker(QoreThreadLock& lock, ImageMonitor& monitor) : locker(lock), call(monitor) {
        monitor.start();
    }

private:
    AutoLocker locker;
    ImageCall call;
};

void QoreMagickImage::setupProgressMonitor() {
    if (wand) {
        monitor.start();
        monitor.attach(wand);
    }
}

bool QoreMagickImage::checkStopped(ExceptionSink* xsink) {
    if (!monitor.check(xsink)) {
        return false;
    }
    // the exception that the stopped call set
    MagickClearException(wand);
    return true;
}

bool QoreMagickImage::checkOpResult(MagickBooleanType ok, const char* context, ExceptionSink* xsink) {
    // ImageMagick can report success for a call that was stopped
    if (checkStopped(xsink)) {
        return false;
    }
    if (ok == MagickFalse) {
        checkMagickError(wand, context, xsink);
        return false;
    }
    return true;
}

//! destroys a list of images when it goes out of scope
class ImageListHolder {
public:
    DLLLOCAL explicit ImageListHolder(Image* images) : images(images) {
    }

    DLLLOCAL ~ImageListHolder() {
        if (images) {
            DestroyImageList(images);
        }
    }

    ImageListHolder(const ImageListHolder&) = delete;
    ImageListHolder& operator=(const ImageListHolder&) = delete;

    //! the first image of the list
    Image* images;
};

//! what images are read from
struct ImageSource {
    //! the data, or nullptr to have ImageMagick open the file
    const void* data;
    size_t len;
    //! the explicit format, if any
    const char* format;
    //! the path of the file, if any
    const char* path;
};

//! returns the number of images in WebP data, whose decoder reads them all without a limit
static MagickSizeType countWebPImages(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    if (len < 12 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WEBP", 4)) {
        return 0;
    }
    MagickSizeType count = 0;
    // each image of an animation is a chunk: the name, the size and the data, padded to an even size
    for (size_t pos = 12; len - pos >= 8;) {
        if (!memcmp(p + pos, "ANMF", 4)) {
            ++count;
        }
        size_t size = p[pos + 4] | (p[pos + 5] << 8) | (p[pos + 6] << 16) | (static_cast<size_t>(p[pos + 7]) << 24);
        size += size & 1;
        pos += 8;
        if (size > len - pos) {
            break;
        }
        pos += size;
    }
    return count;
}

//! returns true if an image needs an alpha channel for the color
static bool hasAlpha(const PixelWand* color) {
    PixelInfo info;
    GetPixelInfo(nullptr, &info);
    PixelGetMagickColor(color, &info);
    return info.alpha_trait != UndefinedPixelTrait;
}

//! pings the images of a file; what is read from a pipe or a device cannot be read again
/** A path can also have what only ImageMagick understands, such as a format before it or a page after it
*/
static Image* pingPath(ImageInfo* info, const char* path, ExceptionInfo* ex) {
    struct stat sbuf;
    if (!stat(path, &sbuf) && !S_ISREG(sbuf.st_mode)) {
        return nullptr;
    }
    CopyMagickString(info->filename, path, MagickPathExtent);
    return PingImage(info, ex);
}

//! returns a new wand with the images that were read, or nullptr if an exception was raised
/** The settings are new for each call: a wand keeps the format of the data that it read last, so data read with it later
    would be decoded in that format (module-imagemagick#10), and its images would be written in it whatever their format

    For restricted calling code, the format that ImageMagick would decode the data in is decided on the data first
    (getDecodeFormat()) and checked (checkDecodeFormat()), and the data is then decoded in that format: ImageMagick
    does not detect it again, so it decodes the bytes that were checked in the format that was checked
    (module-imagemagick#13)

    @param src the data or the file
    @param rule if it is not FR_NONE, only some formats are decoded; a file must be read into memory then
    @param ping true to ping the images instead of decoding them
    @param monitor stops the call; it must live as long as the wand
    @param context the description of the call for errors
*/
static MagickWand* readImages(const ImageSource& src, FormatRule rule, bool ping, ImageMonitor& monitor,
        const char* context, ExceptionSink* xsink) {
    bool restricted = rule != FR_NONE;
    ImageInfoHolder info;
    ExceptionInfoHolder ex;
    if (!info.get() || !ex.get()) {
        xsink->outOfMemory();
        return nullptr;
    }
    std::string magick;
    if (restricted) {
        assert(src.data || !src.len);
        if (!src.len) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "the image data is empty");
            return nullptr;
        }
        magick = getDecodeFormat(src.data, src.len, src.format, src.path);
        if (checkDecodeFormat(magick.c_str(), rule, xsink)) {
            return nullptr;
        }
        // BlobToImage() and PingBlob() read the data with the format as a prefix ("PNG:<name>"), which ImageMagick
        // does not override with the format that it detects; it takes the prefix as one only if no file with the whole
        // name exists (GetPathComponent()), so the name is longer than a file name can be: also when a file or
        // directory named "PNG:" exists, and for the prefixes of the nested reads of coders (such as BMP's
        // "JPEG:<name>")
        CopyMagickString(info->filename, std::string(NAME_MAX + 32, 'x').c_str(), MagickPathExtent);
    } else if (isKnownFormat(src.format)) {
        magick = src.format;
    }
    if (!magick.empty()) {
        CopyMagickString(info->magick, magick.c_str(), MagickPathExtent);
    }
    // ImageMagick checks the number of images itself when it allocates the pixels of one, but its WebP decoder goes on
    if (src.data && checkImageCount(countWebPImages(src.data, src.len), xsink)) {
        return nullptr;
    }
    // the checks count for the time of the call, too
    monitor.start();
    if (src.data && checkMetadata(src.data, src.len, monitor, xsink)) {
        return nullptr;
    }
    // the format that is used decides: the decoder also takes data that ImageMagick does not detect as HEIF data
    bool first_only = src.len && isHeifFormat(restricted ? magick.c_str()
        : getDecodeFormat(src.data, src.len, src.format, src.path).c_str());
    if (first_only) {
        // all images of HEIF data can name the same profile, and nothing limits what the decoder keeps for them
        info->scene = 0;
        info->number_scenes = 1;
    }
    if (restricted) {
        // the decoder would decode the layers that Photoshop stores in a TIFF as PSD data
        SetImageOption(info.get(), "tiff:ignore-layers", "true");
    }
    monitor.attach(info.get());
    ImageListHolder list(nullptr);
    if (!ping && hasMemoryLimit()) {
        // the size is in the header; an image that cannot be pinged gives its error below
        ExceptionInfoHolder ping_ex;
        list.images = src.data ? PingBlob(info.get(), src.data, src.len, ping_ex.get())
            : pingPath(info.get(), src.path, ping_ex.get());
        double bytes = 0;
        for (Image* image = list.images; image; image = GetNextImageInList(image)) {
            NewImages images(image);
            images.add(images.columns, images.rows);
            bytes += images.getSize() + getPaletteSize(image);
        }
        if (monitor.check(xsink) || checkImageMemory(bytes, xsink)) {
            return nullptr;
        }
        if (list.images) {
            DestroyImageList(list.images);
            list.images = nullptr;
        }
    }
    if (src.data) {
        list.images = ping ? PingBlob(info.get(), src.data, src.len, ex.get())
            : BlobToImage(info.get(), src.data, src.len, ex.get());
    } else {
        CopyMagickString(info->filename, src.path, MagickPathExtent);
        list.images = ping ? PingImage(info.get(), ex.get()) : ReadImage(info.get(), ex.get());
    }
    // ImageMagick can return the images that it read before the call was stopped
    if (monitor.check(xsink)) {
        return nullptr;
    }
    if (!list.images) {
        if (!checkMagickError(ex.get(), context, xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "%s", context);
        }
        return nullptr;
    }
    list.images = GetFirstImageInList(list.images);
    if (first_only && GetNextImageInList(list.images)) {
        // the decoder stops after the second image
        DestroyImageList(SplitImageList(list.images));
    }
    if (checkImageCount(GetImageListLength(list.images), xsink)) {
        return nullptr;
    }
    if (restricted) {
        // the images get the file's name
        for (Image* image = list.images; image; image = GetNextImageInList(image)) {
            CopyMagickString(image->filename, src.path ? src.path : "", MagickPathExtent);
        }
    }
    // the wand gets the first image, and the others are moved into its list
    MagickWandHolder pw(NewMagickWandFromImage(list.images), DestroyMagickWand);
    Image* first = pw ? GetImageFromMagickWand(pw.get()) : nullptr;
    if (!first) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "cannot allocate a wand for the images read");
        return nullptr;
    }
    DestroyImage(RemoveFirstImageFromList(&list.images));
    if (list.images) {
        AppendImageToList(&first, list.images);
        list.images = nullptr;
    }
    MagickResetIterator(pw.get());
    return pw.release();
}

//! reads a file; if only some formats are used, its data is read into memory first, so its format is decided on the
//! bytes that are decoded
static MagickWand* readImageFile(const char* path, FormatRule rule, bool ping, ImageMonitor& monitor,
        const char* context, ExceptionSink* xsink) {
    if (rule == FR_NONE) {
        return readImages({nullptr, 0, nullptr, path}, rule, ping, monitor, context, xsink);
    }
    std::vector<unsigned char> buf;
    if (readRegularFile(path, buf, xsink)) {
        return nullptr;
    }
    return readImages({buf.data(), buf.size(), nullptr, path}, rule, ping, monitor, context, xsink);
}

//! returns the information of the image in the given wand
/** @param pinged the image has no pixels; ImageMagick would go through all of them for the number of colors and the
    signature, although there are none
*/
static QoreHashNode* makeImageInfo(MagickWand* pw, bool pinged, ExceptionSink* xsink) {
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
    h->setKeyValue("colors", static_cast<int64>(pinged ? 0 : MagickGetImageColors(pw)), xsink);
    char* sig = pinged ? nullptr : MagickGetImageSignature(pw);
    h->setKeyValue("signature", new QoreStringNode(sig ? sig : ""), xsink);
    if (sig) {
        MagickRelinquishMemory(sig);
    }
    return h.release();
}

//! returns the information of a pinged image, or nullptr if an exception was raised
static QoreHashNode* pingInfo(MagickWand* pw, ImageMonitor& monitor, ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> h(makeImageInfo(pw, true, xsink), xsink);
    return monitor.check(xsink) || *xsink ? nullptr : h.release();
}

//! returns the rule for the formats of a call; the restriction of the calling code comes first
static FormatRule getRule(bool sandboxed, bool untrusted) {
    return callerRestrictsFormats(sandboxed) ? FR_CALLER : (untrusted ? FR_IMAGE : FR_NONE);
}

//! checks a path that a method reads or writes; returns 0 if it can be used, -1 if an exception was raised
/** @param untrusted true if the image comes from an untrusted source
    @param rule set to the rule for the formats of the call
*/
static int checkPath(const char* path, int access, bool untrusted, FormatRule& rule, ExceptionSink* xsink) {
    // a path of the calling code (also of the code that a host-created object was lent to; module-imagemagick#10)
    if (checkCallerPath(path, xsink)) {
        return -1;
    }
    // the policy of the sandbox that governs the code that calls the method (module-imagemagick#11)
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    rule = getRule(static_cast<bool>(smh), untrusted);
    // ImageMagick file name syntax selects a format or opens another file (module-imagemagick#13); the name of a file
    // that is read for an image from an untrusted source is not given to ImageMagick, so it can have any characters
    if ((rule == FR_CALLER || (rule == FR_IMAGE && (access & QSEC_WRITE))) && checkMagickFileName(path, rule, xsink)) {
        return -1;
    }
    if (smh && !smh->checkFilesystemAccess(path, access, xsink)) {
        return -1;
    }
    return 0;
}

FormatRule QoreMagickImage::getFormatRule() const {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    return getRule(static_cast<bool>(smh), untrusted);
}

int QoreMagickImage::addImages(MagickWand* pw, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    size_t old_size = account.get();
    if (account.set(old_size + getExtraMemory(GetImageFromMagickWand(pw)), xsink)) {
        return -1;
    }
    if (MagickAddImage(wand, pw) == MagickFalse) {
        account.set(old_size, xsink);
        if (!checkMagickError(wand, "error adding the images read", xsink)) {
            xsink->raiseException("IMAGEMAGICK-ERROR", "error adding the images read");
        }
        return -1;
    }
    monitor.attach(wand);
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

int QoreMagickImage::checkNoDirectory(FormatRule rule, ExceptionSink* xsink) {
    // a montage directory (read from MIFF data) names images that ImageMagick reads with full file name syntax when
    // the image is identified verbosely or written as JSON, YAML or INFO
    Image* image = GetImageFromMagickWand(wand);
    for (image = image ? GetFirstImageInList(image) : nullptr; image; image = GetNextImageInList(image)) {
        if (image->directory) {
            if (rule == FR_IMAGE) {
                xsink->raiseException("IMAGEMAGICK-FORMAT-ERROR", "the image has a montage directory, which names "
                    "other images that ImageMagick reads when it describes the image");
                return -1;
            }
            xsink->raiseException("PERMISSION-DENIED", "the image has a montage directory, which names other images "
                "that ImageMagick reads when it describes the image, and the calling code (also the code that a "
                "host-created object was lent to) is restricted from the FILESYSTEM, NETWORK, EXTERNAL_PROCESS or "
                "PROCESS_CONTROL functional domain, or a sandbox governs it");
            return -1;
        }
    }
    return 0;
}

int QoreMagickImage::checkOutputFormat(const char* path, bool all, FormatRule rule, ExceptionSink* xsink) {
    if (checkNoDirectory(rule, xsink)) {
        return -1;
    }
    size_t frames = all ? MagickGetNumberImages(wand) : 1;
    // the format that ImageMagick writes in: the wand's format (set by an explicit read format; WriteImages() does
    // not use it), else the file name's; the file name's extension, which WriteImage() falls back to when the format
    // has no encoder (WriteImage(), WriteImages(), ImageToBlob())
    bool found = false;
    if (!all) {
        char* wf = MagickGetFormat(wand);
        std::string magick = getOutputFormat(wf, path, frames);
        if (wf) {
            MagickRelinquishMemory(wf);
        }
        int rc = checkEncodeFormat(magick.c_str(), path ? "the output file or the image" : "the image", rule, xsink);
        if (rc < 0) {
            return -1;
        }
        found = rc > 0;
    }
    if (path) {
        int rc = checkEncodeFormat(getOutputFormat(nullptr, path, frames).c_str(), "the output file", rule, xsink);
        if (rc < 0) {
            return -1;
        }
        found = found || rc > 0;
    }
    if (found) {
        return 0;
    }
    // otherwise ImageMagick writes each image in its own format; if it does not know that, it takes the file name's
    // extension as it is, which can name a format that SetImageInfo() does not take, such as "svgz" (WriteImage())
    char extension[MagickPathExtent] = "";
    if (path) {
        GetPathComponent(path, ExtensionPath, extension);
    }
    Image* image = GetImageFromMagickWand(wand);
    if (image && all) {
        image = GetFirstImageInList(image);
    }
    for (; image; image = all ? GetNextImageInList(image) : nullptr) {
        int rc = checkEncodeFormat(image->magick, "the image", rule, xsink);
        if (!rc) {
            rc = checkEncodeFormat(extension, "the output file", rule, xsink);
        }
        if (rc < 0) {
            return -1;
        }
    }
    return 0;
}

int QoreMagickImage::checkNumberedFiles(const char* path, bool adjoin, ExceptionSink* xsink) {
    QoreSandboxManagerHelper smh(QoreSandboxManagerHelper::Policy);
    size_t frames = MagickGetNumberImages(wand);
    if (!smh || frames < 2) {
        return 0;
    }
    ImageInfoHolder info;
    ExceptionInfoHolder ex;
    if (!info.get() || !ex.get()) {
        xsink->outOfMemory();
        return -1;
    }
    // as in WriteImages(): one file if the format can have several images
    info->adjoin = adjoin ? MagickTrue : MagickFalse;
    CopyMagickString(info->filename, path, MagickPathExtent);
    SetImageInfo(info.get(), frames, ex.get());
    // if the file name decides no format, the first image is written to a file with its number
    bool one = info->adjoin != MagickFalse;
    if (one && *info->magick) {
        return 0;
    }
    // the images are numbered from that of the first one if their own numbers do not go up
    const Image* first = GetFirstImageInList(GetImageFromMagickWand(wand));
    bool renumber = false;
    for (const Image* p = first; GetNextImageInList(p); p = GetNextImageInList(p)) {
        if (p->scene >= GetNextImageInList(p)->scene) {
            renumber = true;
            break;
        }
    }
    // the names as in OpenBlob()
    char root[MagickPathExtent];
    char extension[MagickPathExtent];
    GetPathComponent(path, RootPath, root);
    GetPathComponent(path, ExtensionPath, extension);
    size_t scene = first->scene;
    for (const Image* p = first; p; p = GetNextImageInList(p), ++scene) {
        std::string name = std::string(root) + "-" + std::to_string(renumber ? scene : p->scene);
        if (*extension) {
            name += std::string(".") + extension;
        }
        if (!smh->checkFilesystemAccess(name.c_str(), QSEC_WRITE | QSEC_CREATE, xsink)) {
            return -1;
        }
        if (one) {
            break;
        }
    }
    return 0;
}

int QoreMagickImage::setImageFormat(const char* format, ExceptionSink* xsink) {
    if (MagickSetImageFormat(wand, format) == MagickFalse) {
        if (!checkStopped(xsink)) {
            MagickClearException(wand);
            xsink->raiseException("IMAGEMAGICK-ERROR", "error setting image format: ImageMagick has no format '%s'",
                format);
        }
        return -1;
    }
    return 0;
}

QoreMagickImage::QoreMagickImage(const char* path, ExceptionSink* xsink, bool untrusted) : wand(NewMagickWand()),
        untrusted(untrusted) {
    setupProgressMonitor();
    readFile(path, xsink);
}

QoreMagickImage::QoreMagickImage(const BinaryNode* data, ExceptionSink* xsink, bool untrusted)
        : wand(NewMagickWand()), untrusted(untrusted) {
    setupProgressMonitor();
    readData(data, xsink);
}

QoreMagickImage::QoreMagickImage(const BinaryNode* data, const char* format,
                                 ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    readDataWithFormat(data, format, xsink);
}

QoreMagickImage::QoreMagickImage(size_t width, size_t height, const char* background,
                                 ExceptionSink* xsink) : wand(NewMagickWand()) {
    setupProgressMonitor();
    ImageCall call(monitor);
    PixelWandHelper pw(background);
    NewImages images(nullptr, pw.get());
    images.add(static_cast<double>(width), static_cast<double>(height));
    if (account.set(getExtraMemory(nullptr), xsink) || images.check(xsink)) {
        return;
    }
    checkOpResult(MagickNewImage(wand, width, height, pw), "error creating new image", xsink);
}

QoreMagickImage::QoreMagickImage(const QoreMagickImage& old,
                                 ExceptionSink* xsink) : wand(old.cloneWand()), untrusted(old.untrusted) {
    if (!wand) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "failed to clone MagickWand");
        return;
    }
    setupProgressMonitor();
    account.set(getExtraMemory(GetImageFromMagickWand(wand)), xsink);
}

int QoreMagickImage::addExtraMemory(size_t bytes, ExceptionSink* xsink) {
    if (!hasMemoryLimit()) {
        return 0;
    }
    bytes += getExtraMemory(nullptr);
    // what replaces another value is counted twice until all is counted again, which takes time: this is only done if
    // the size is twice as large as the last time or if it does not fit
    size_t size = account.get() + bytes;
    if (size <= 2 * counted_size) {
        ExceptionSink full;
        if (!account.set(size, &full)) {
            return 0;
        }
        full.clear();
    }
    counted_size = getExtraMemory(GetImageFromMagickWand(wand)) + bytes;
    return account.set(counted_size, xsink);
}

int QoreMagickImage::checkNewSize(double width, double height, ExceptionSink* xsink) {
    NewImages images(GetImageFromMagickWand(wand));
    images.add(width, height);
    return images.check(xsink);
}

MagickWand* QoreMagickImage::cloneWand() const {
    AutoLocker al(lock);
    return CloneMagickWand(wand);
}

MagickWand* QoreMagickImage::cloneSource(const QoreMagickImage& source, ExceptionSink* xsink) {
    MagickWand* rv = source.cloneWand();
    if (!rv) {
        xsink->raiseException("IMAGEMAGICK-ERROR", "failed to clone MagickWand");
        return nullptr;
    }
    monitor.attach(rv);
    return rv;
}

QoreMagickImage::~QoreMagickImage() {
    if (wand) {
        DestroyMagickWand(wand);
    }
}

// --- I/O ---

void QoreMagickImage::readFile(const char* path, ExceptionSink* xsink) {
    FormatRule rule;
    if (checkPath(path, QSEC_READ, untrusted, rule, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "reading image file")) {
        return;
    }
    ImageMonitor read_monitor;
    ImageCall call(read_monitor);
    MagickWandHolder pw(readImageFile(path, rule, false, read_monitor, "error reading image file", xsink),
        DestroyMagickWand);
    if (pw) {
        addImages(pw.get(), xsink);
    }
}

void QoreMagickImage::readData(const BinaryNode* data, ExceptionSink* xsink) {
    readDataWithFormat(data, nullptr, xsink);
}

void QoreMagickImage::readDataWithFormat(const BinaryNode* data, const char* format,
                                         ExceptionSink* xsink) {
    // Check for I/O interrupt before blob read operation
    if (qore_check_cancel(xsink, "reading image from binary data")) {
        return;
    }
    // for restricted code, a format that ImageMagick decodes with an external program or whose data names other files
    // is refused (module-imagemagick#8, #13)
    ImageMonitor read_monitor;
    ImageCall call(read_monitor);
    MagickWandHolder pw(readImages({data->getPtr() ? data->getPtr() : "", data->size(), format, nullptr},
        getFormatRule(), false, read_monitor, format ? "error reading image from binary data with format"
        : "error reading image from binary data", xsink), DestroyMagickWand);
    if (pw) {
        addImages(pw.get(), xsink);
    }
}

QoreHashNode* QoreMagickImage::pingFile(const char* path, ExceptionSink* xsink) {
    FormatRule rule;
    if (checkPath(path, QSEC_READ, untrusted, rule, xsink)) {
        return nullptr;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "pinging image file")) {
        return nullptr;
    }
    ImageMonitor ping_monitor;
    ImageCall call(ping_monitor);
    MagickWandHolder pw(readImageFile(path, rule, true, ping_monitor, "error pinging image file", xsink),
        DestroyMagickWand);
    return pw ? pingInfo(pw.get(), ping_monitor, xsink) : nullptr;
}

QoreHashNode* QoreMagickImage::pingData(const BinaryNode* data, ExceptionSink* xsink) {
    if (qore_check_cancel(xsink, "pinging image data")) {
        return nullptr;
    }
    ImageMonitor ping_monitor;
    ImageCall call(ping_monitor);
    MagickWandHolder pw(readImages({data->getPtr() ? data->getPtr() : "", data->size(), nullptr, nullptr},
        getFormatRule(), true, ping_monitor, "error pinging image data", xsink), DestroyMagickWand);
    return pw ? pingInfo(pw.get(), ping_monitor, xsink) : nullptr;
}

void QoreMagickImage::writeFile(const char* path, ExceptionSink* xsink) {
    FormatRule rule;
    if (checkPath(path, QSEC_WRITE | QSEC_CREATE, untrusted, rule, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "writing image file")) {
        return;
    }
    ImageCallLocker al(lock, monitor);
    // only formats that ImageMagick writes itself and to one file (module-imagemagick#13)
    if (rule != FR_NONE && checkOutputFormat(path, false, rule, xsink)) {
        return;
    }
    checkOpResult(MagickWriteImage(wand, path), "error writing image file", xsink);
}

void QoreMagickImage::writeFiles(const char* path, bool adjoin, ExceptionSink* xsink) {
    FormatRule rule;
    if (checkPath(path, QSEC_WRITE | QSEC_CREATE, untrusted, rule, xsink)) {
        return;
    }
    // Check for I/O interrupt before file operation
    if (qore_check_cancel(xsink, "writing image files")) {
        return;
    }
    ImageCallLocker al(lock, monitor);
    // only formats that ImageMagick writes itself and to one file (module-imagemagick#13)
    if (rule != FR_NONE && (checkOutputFormat(path, true, rule, xsink) || checkNumberedFiles(path, adjoin, xsink))) {
        return;
    }
    checkOpResult(MagickWriteImages(wand, path, adjoin ? MagickTrue : MagickFalse), "error writing image files", xsink);
}

BinaryNode* QoreMagickImage::toData(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // only formats that ImageMagick writes itself and to one file (module-imagemagick#13)
    FormatRule rule = getFormatRule();
    if (rule != FR_NONE && checkOutputFormat(nullptr, false, rule, xsink)) {
        return nullptr;
    }
    size_t length;
    unsigned char* data = MagickGetImageBlob(wand, &length);
    if (!data) {
        if (!checkStopped(xsink)) {
            checkMagickError(wand, "error getting image data", xsink);
        }
        return nullptr;
    }
    if (checkStopped(xsink)) {
        MagickRelinquishMemory(data);
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> rv(new BinaryNode());
    rv->append(data, length);
    MagickRelinquishMemory(data);
    return rv.release();
}

BinaryNode* QoreMagickImage::toDataWithFormat(const char* format, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // Save current format
    char* old_format = MagickGetImageFormat(wand);
    if (setImageFormat(format, xsink)) {
        if (old_format) {
            MagickRelinquishMemory(old_format);
        }
        return nullptr;
    }
    size_t length;
    // only formats that ImageMagick writes itself and to one file (module-imagemagick#13)
    FormatRule rule = getFormatRule();
    unsigned char* data = rule != FR_NONE && checkOutputFormat(nullptr, false, rule, xsink)
        ? nullptr
        : MagickGetImageBlob(wand, &length);
    // Restore format
    if (old_format) {
        MagickSetImageFormat(wand, old_format);
        MagickRelinquishMemory(old_format);
    }
    if (!data) {
        if (!*xsink && !checkStopped(xsink)) {
            checkMagickError(wand, "error getting image data in format", xsink);
        }
        return nullptr;
    }
    if (checkStopped(xsink)) {
        MagickRelinquishMemory(data);
        return nullptr;
    }
    SimpleRefHolder<BinaryNode> rv(new BinaryNode());
    rv->append(data, length);
    MagickRelinquishMemory(data);
    return rv.release();
}

// --- Info/Metadata ---

int64 QoreMagickImage::getWidth(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetImageWidth(wand));
}

int64 QoreMagickImage::getHeight(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetImageHeight(wand));
}

QoreStringNode* QoreMagickImage::getFormat(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    char* fmt = MagickGetImageFormat(wand);
    QoreStringNode* rv = new QoreStringNode(fmt ? fmt : "");
    if (fmt) {
        MagickRelinquishMemory(fmt);
    }
    return rv;
}

void QoreMagickImage::setFormat(const char* format, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    setImageFormat(format, xsink);
}

int64 QoreMagickImage::getDepth(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetImageDepth(wand));
}

void QoreMagickImage::setDepth(int64 depth, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSetImageDepth(wand, static_cast<size_t>(depth)), "error setting image depth", xsink);
}

QoreStringNode* QoreMagickImage::getColorspace(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return new QoreStringNode(colorspaceTypeToString(MagickGetImageColorspace(wand)));
}

void QoreMagickImage::setColorspace(const char* cs, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    ColorspaceType cst = stringToColorspaceType(cs, xsink);
    if (*xsink) {
        return;
    }
    checkOpResult(MagickSetImageColorspace(wand, cst), "error setting colorspace", xsink);
}

QoreStringNode* QoreMagickImage::getImageType(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    SimpleRefHolder<QoreStringNode> rv(new QoreStringNode(imageTypeToString(MagickGetImageType(wand))));
    return checkStopped(xsink) ? nullptr : rv.release();
}

QoreHashNode* QoreMagickImage::getResolution(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    double x, y;
    MagickGetImageResolution(wand, &x, &y);
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(hashdeclImageResolutionInfo, xsink), xsink);
    h->setKeyValue("x", x, xsink);
    h->setKeyValue("y", y, xsink);
    return h.release();
}

void QoreMagickImage::setResolution(double x, double y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSetImageResolution(wand, x, y), "error setting resolution", xsink);
}

int64 QoreMagickImage::getCompressionQuality(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetImageCompressionQuality(wand));
}

void QoreMagickImage::setCompressionQuality(int64 quality, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSetImageCompressionQuality(wand, static_cast<size_t>(quality)), "error setting compression quality", xsink);
}

QoreStringNode* QoreMagickImage::getSignature(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    char* sig = MagickGetImageSignature(wand);
    SimpleRefHolder<QoreStringNode> rv(new QoreStringNode(sig ? sig : ""));
    if (sig) {
        MagickRelinquishMemory(sig);
    }
    return checkStopped(xsink) ? nullptr : rv.release();
}

QoreStringNode* QoreMagickImage::identify(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // the verbose identification reads the images of a montage directory (module-imagemagick#13)
    FormatRule rule = getFormatRule();
    if (rule != FR_NONE && checkNoDirectory(rule, xsink)) {
        return nullptr;
    }
    char* id = MagickIdentifyImage(wand);
    if (checkStopped(xsink)) {
        if (id) {
            MagickRelinquishMemory(id);
        }
        return nullptr;
    }
    QoreStringNode* rv = new QoreStringNode(id ? id : "");
    if (id) {
        MagickRelinquishMemory(id);
    }
    return rv;
}

int64 QoreMagickImage::getColors(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    int64 rv = static_cast<int64>(MagickGetImageColors(wand));
    return checkStopped(xsink) ? 0 : rv;
}

int64 QoreMagickImage::getNumberImages(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetNumberImages(wand));
}

QoreHashNode* QoreMagickImage::getInfo(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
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
    return checkStopped(xsink) || *xsink ? nullptr : h.release();
}

// --- Properties/Profiles ---

QoreStringNode* QoreMagickImage::getProperty(const char* name, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    char* value = MagickGetImageProperty(wand, name);
    if (!value) {
        return nullptr;
    }
    QoreStringNode* rv = new QoreStringNode(value);
    MagickRelinquishMemory(value);
    return rv;
}

QoreHashNode* QoreMagickImage::getProperties(const char* pattern, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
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
    ImageCallLocker al(lock, monitor);
    if (!addExtraMemory(strlen(name) + strlen(value), xsink)) {
        checkOpResult(MagickSetImageProperty(wand, name, value), "error setting image property", xsink);
    }
}

void QoreMagickImage::deleteProperty(const char* name, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickDeleteImageProperty(wand, name), "error deleting image property", xsink);
    // counted again with the next value
    counted_size = 0;
}

BinaryNode* QoreMagickImage::getProfile(const char* name, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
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
    ImageCallLocker al(lock, monitor);
    if (!addExtraMemory(data->size(), xsink)) {
        checkOpResult(MagickSetImageProfile(wand, name, data->getPtr(), data->size()), "error setting image profile",
            xsink);
    }
}

QoreListNode* QoreMagickImage::getProfileNames(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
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
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickStripImage(wand), "error stripping image", xsink);
    // counted again with the next value
    counted_size = 0;
}

// --- Resize ---

void QoreMagickImage::resize(int64 width, int64 height, const char* filter, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    FilterType ft = stringToFilterType(filter, xsink);
    if (*xsink) {
        return;
    }
    NewImages images(GetImageFromMagickWand(wand));
    // as in ResizeImage(): without a filter, there is no work for the same size
    if (ft != UndefinedFilter || images.columns != static_cast<double>(width)
        || images.rows != static_cast<double>(height)) {
        images.addResized(static_cast<double>(width), static_cast<double>(height));
    }
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickResizeImage(wand, static_cast<size_t>(width), static_cast<size_t>(height), ft),
                  "error resizing image", xsink);
}

void QoreMagickImage::scale(int64 width, int64 height, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(static_cast<double>(width), static_cast<double>(height), xsink)) {
        return;
    }
    checkOpResult(MagickScaleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)), "error scaling image", xsink);
}

void QoreMagickImage::thumbnail(int64 width, int64 height, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand));
    if (images.columns > 2.0 * static_cast<double>(width) && images.rows > 2.0 * static_cast<double>(height)) {
        // the image is made smaller in steps
        images.add(static_cast<double>(width), static_cast<double>(height));
    } else {
        images.addResized(static_cast<double>(width), static_cast<double>(height));
    }
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickThumbnailImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)), "error creating thumbnail", xsink);
}

void QoreMagickImage::adaptiveResize(int64 width, int64 height, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(static_cast<double>(width), static_cast<double>(height), xsink)) {
        return;
    }
    checkOpResult(MagickAdaptiveResizeImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)), "error adaptive resizing image", xsink);
}

void QoreMagickImage::sample(int64 width, int64 height, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(static_cast<double>(width), static_cast<double>(height), xsink)) {
        return;
    }
    checkOpResult(MagickSampleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height)), "error sampling image", xsink);
}

void QoreMagickImage::resample(double x_res, double y_res, const char* filter, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    FilterType ft = stringToFilterType(filter, xsink);
    if (*xsink) {
        return;
    }
    double x = 0, y = 0;
    MagickGetImageResolution(wand, &x, &y);
    // as in ResampleImage()
    NewImages images(GetImageFromMagickWand(wand));
    images.addResized(images.columns * x_res / (x > 0 ? x : 72.0), images.rows * y_res / (y > 0 ? y : 72.0));
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickResampleImage(wand, x_res, y_res, ft), "error resampling image", xsink);
}

void QoreMagickImage::liquidRescale(int64 width, int64 height, double delta_x, double rigidity,
                                    ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand));
    if (images.columns == static_cast<double>(width) && images.rows == static_cast<double>(height)) {
        // nothing is done
    } else if (width > 2 && height > 2) {
        // as in LiquidRescaleImage()
        images.addWork(MaxPixelChannels * sizeof(float));
        images.add(static_cast<double>(width), static_cast<double>(height));
    } else {
        images.addResized(static_cast<double>(width), static_cast<double>(height));
    }
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickLiquidRescaleImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                                 delta_x, rigidity), "error liquid rescaling image", xsink);
}

// --- Crop ---

void QoreMagickImage::crop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickCropImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                        static_cast<ssize_t>(x), static_cast<ssize_t>(y)), "error cropping image", xsink);
}

void QoreMagickImage::trim(double fuzz, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickTrimImage(wand, fuzz), "error trimming image", xsink);
}

void QoreMagickImage::extent(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(static_cast<double>(width), static_cast<double>(height), xsink)) {
        return;
    }
    checkOpResult(MagickExtentImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                          static_cast<ssize_t>(x), static_cast<ssize_t>(y)), "error extending image", xsink);
}

void QoreMagickImage::chop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickChopImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                        static_cast<ssize_t>(x), static_cast<ssize_t>(y)), "error chopping image", xsink);
}

void QoreMagickImage::shave(int64 columns, int64 rows, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickShaveImage(wand, static_cast<size_t>(columns), static_cast<size_t>(rows)), "error shaving image", xsink);
}

void QoreMagickImage::splice(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(MagickGetImageWidth(wand) + static_cast<double>(width),
        MagickGetImageHeight(wand) + static_cast<double>(height), xsink)) {
        return;
    }
    checkOpResult(MagickSpliceImage(wand, static_cast<size_t>(width), static_cast<size_t>(height),
                          static_cast<ssize_t>(x), static_cast<ssize_t>(y)), "error splicing image", xsink);
}

// --- Transform ---

void QoreMagickImage::rotate(double degrees, const char* background, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw(background);
    NewImages images(GetImageFromMagickWand(wand), pw.get());
    double w = images.columns, h = images.rows;
    if (fmod(degrees, 90) == 0) {
        images.addOld(w, h);
    } else {
        double sine = fabs(sin(degrees * M_PI / 180)), cosine = fabs(cos(degrees * M_PI / 180));
        images.addConverted();
        // the result has at least one more column and row for the edges
        images.add(w * cosine + h * sine + 1, w * sine + h * cosine + 1);
    }
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickRotateImage(wand, pw, degrees), "error rotating image", xsink);
}

void QoreMagickImage::flip(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickFlipImage(wand), "error flipping image", xsink);
}

void QoreMagickImage::flop(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickFlopImage(wand), "error flopping image", xsink);
}

void QoreMagickImage::transpose(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickTransposeImage(wand), "error transposing image", xsink);
}

void QoreMagickImage::transverse(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickTransverseImage(wand), "error transversing image", xsink);
}

void QoreMagickImage::shear(double x, double y, const char* background, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw(background);
    // as in ShearImage(): the image gets an alpha channel and a border that is cut off after the work
    NewImages images(GetImageFromMagickWand(wand), pw.get(), true);
    double shear_x = fabs(tan(fmod(x, 360) * M_PI / 180)), shear_y = fabs(tan(fmod(y, 360) * M_PI / 180));
    if (shear_x != 0 || shear_y != 0) {
        double w = images.columns, h = images.rows;
        double wide = w + floor(shear_x * h + 0.5);
        images.add(w + 2 * ceil(w + (shear_x * h - w) / 2 - 0.5), h + 2 * ceil(h + (shear_y * wide - h) / 2 - 0.5));
        images.add(w, h);
    }
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickShearImage(wand, pw, x, y), "error shearing image", xsink);
}

void QoreMagickImage::deskew(double threshold, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickDeskewImage(wand, threshold), "error deskewing image", xsink);
}

void QoreMagickImage::autoOrient(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickAutoOrientImage(wand), "error auto-orienting image", xsink);
}

// --- Blur/Sharpen ---

void QoreMagickImage::blur(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickBlurImage(wand, radius, sigma), "error blurring image", xsink);
}

void QoreMagickImage::gaussianBlur(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickGaussianBlurImage(wand, radius, sigma), "error gaussian blurring image", xsink);
}

void QoreMagickImage::adaptiveBlur(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickAdaptiveBlurImage(wand, radius, sigma), "error adaptive blurring image", xsink);
}

void QoreMagickImage::sharpen(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSharpenImage(wand, radius, sigma), "error sharpening image", xsink);
}

void QoreMagickImage::adaptiveSharpen(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickAdaptiveSharpenImage(wand, radius, sigma), "error adaptive sharpening image", xsink);
}

void QoreMagickImage::unsharpMask(double radius, double sigma, double gain, double threshold,
                                  ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickUnsharpMaskImage(wand, radius, sigma, gain, threshold), "error unsharp masking image", xsink);
}

void QoreMagickImage::motionBlur(double radius, double sigma, double angle, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickMotionBlurImage(wand, radius, sigma, angle), "error motion blurring image", xsink);
}

void QoreMagickImage::selectiveBlur(double radius, double sigma, double threshold,
                                    ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSelectiveBlurImage(wand, radius, sigma, threshold), "error selective blurring image", xsink);
}

void QoreMagickImage::rotationalBlur(double angle, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickRotationalBlurImage(wand, angle), "error rotational blurring image", xsink);
}

// --- Color ---

void QoreMagickImage::brightnessContrast(double brightness, double contrast, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickBrightnessContrastImage(wand, brightness, contrast), "error adjusting brightness/contrast", xsink);
}

void QoreMagickImage::gamma(double value, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickGammaImage(wand, value), "error adjusting gamma", xsink);
}

void QoreMagickImage::level(double black, double gamma_val, double white, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickLevelImage(wand, black, gamma_val, white), "error adjusting levels", xsink);
}

void QoreMagickImage::modulate(double brightness, double saturation, double hue,
                               ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickModulateImage(wand, brightness, saturation, hue), "error modulating image", xsink);
}

void QoreMagickImage::negate(bool gray_only, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickNegateImage(wand, gray_only ? MagickTrue : MagickFalse), "error negating image", xsink);
}

void QoreMagickImage::normalize(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickNormalizeImage(wand), "error normalizing image", xsink);
}

void QoreMagickImage::equalize(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickEqualizeImage(wand), "error equalizing image", xsink);
}

void QoreMagickImage::autoGamma(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickAutoGammaImage(wand), "error auto gamma", xsink);
}

void QoreMagickImage::autoLevel(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickAutoLevelImage(wand), "error auto level", xsink);
}

void QoreMagickImage::sigmoidalContrast(bool sharpen_flag, double strength, double midpoint,
                                        ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSigmoidalContrastImage(wand, sharpen_flag ? MagickTrue : MagickFalse,
                                     strength, midpoint), "error adjusting sigmoidal contrast", xsink);
}

void QoreMagickImage::contrastStretch(double black, double white, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickContrastStretchImage(wand, black, white), "error stretching contrast", xsink);
}

void QoreMagickImage::linearStretch(double black, double white, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickLinearStretchImage(wand, black, white), "error linear stretching", xsink);
}

void QoreMagickImage::enhance(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickEnhanceImage(wand), "error enhancing image", xsink);
}

void QoreMagickImage::whiteBalance(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand), true);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickWhiteBalanceImage(wand), "error white balancing image", xsink);
}

void QoreMagickImage::transformColorspace(const char* cs, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    ColorspaceType cst = stringToColorspaceType(cs, xsink);
    if (*xsink) {
        return;
    }
    NewImages images(GetImageFromMagickWand(wand));
    images.setColorChannels(cst == CMYKColorspace ? 4 : cst == GRAYColorspace || cst == LinearGRAYColorspace ? 1 : 3);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickTransformImageColorspace(wand, cst), "error transforming colorspace", xsink);
}

// --- Effects ---

void QoreMagickImage::charcoal(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickCharcoalImage(wand, radius, sigma), "error applying charcoal effect", xsink);
}

void QoreMagickImage::edge(double radius, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickEdgeImage(wand, radius), "error applying edge effect", xsink);
}

void QoreMagickImage::emboss(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickEmbossImage(wand, radius, sigma), "error applying emboss effect", xsink);
}

void QoreMagickImage::oilPaint(double radius, double sigma, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickOilPaintImage(wand, radius, sigma), "error applying oil paint effect", xsink);
}

void QoreMagickImage::sketch(double radius, double sigma, double angle, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // as in SketchImage(): two images of twice the width and height
    NewImages images(GetImageFromMagickWand(wand));
    images.add(4 * images.columns, 2 * images.rows);
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickSketchImage(wand, radius, sigma, angle), "error applying sketch effect", xsink);
}

void QoreMagickImage::solarize(double threshold, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand), true);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickSolarizeImage(wand, threshold), "error solarizing image", xsink);
}

void QoreMagickImage::sepiaTone(double threshold, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSepiaToneImage(wand, threshold), "error applying sepia tone", xsink);
}

void QoreMagickImage::vignette(double radius, double sigma, int64 x, int64 y,
                               ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand), false, true);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickVignetteImage(wand, radius, sigma, static_cast<ssize_t>(x),
                            static_cast<ssize_t>(y)), "error applying vignette", xsink);
}

void QoreMagickImage::shadow(double alpha, double sigma, int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // as in ShadowImage(): three images with a border and an alpha channel
    NewImages images(GetImageFromMagickWand(wand), true, true);
    double border = sigma > 0 ? 2 * floor(2 * sigma + 0.5) : 0;
    images.add(3 * (images.columns + border), images.rows + border);
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickShadowImage(wand, alpha, sigma, static_cast<ssize_t>(x),
                          static_cast<ssize_t>(y)), "error applying shadow", xsink);
}

void QoreMagickImage::shade(bool gray, double azimuth, double elevation, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickShadeImage(wand, gray ? MagickTrue : MagickFalse, azimuth, elevation), "error applying shade", xsink);
}

void QoreMagickImage::wave(double amplitude, double wavelength, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    if (checkNewSize(MagickGetImageWidth(wand), MagickGetImageHeight(wand) + 2 * fabs(amplitude), xsink)) {
        return;
    }
    checkOpResult(MagickWaveImage(wand, amplitude, wavelength, BilinearInterpolatePixel), "error applying wave", xsink);
}

void QoreMagickImage::swirl(double degrees, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSwirlImage(wand, degrees, BilinearInterpolatePixel), "error applying swirl", xsink);
}

void QoreMagickImage::implode(double amount, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickImplodeImage(wand, amount, BilinearInterpolatePixel), "error applying implode", xsink);
}

void QoreMagickImage::despeckle(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickDespeckleImage(wand), "error despeckling image", xsink);
}

void QoreMagickImage::posterize(int64 levels, bool dither, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NewImages images(GetImageFromMagickWand(wand));
    images.setPalette(GetImageFromMagickWand(wand));
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickPosterizeImage(wand, static_cast<size_t>(levels),
                             dither ? RiemersmaDitherMethod : NoDitherMethod), "error posterizing image", xsink);
}

void QoreMagickImage::threshold(double value, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickThresholdImage(wand, value), "error thresholding image", xsink);
}

void QoreMagickImage::addNoise(const char* noise_type, double attenuate, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    NoiseType nt = stringToNoiseType(noise_type, xsink);
    if (*xsink) {
        return;
    }
    checkOpResult(MagickAddNoiseImage(wand, nt, attenuate), "error adding noise", xsink);
}

void QoreMagickImage::blueShift(double factor, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickBlueShiftImage(wand, factor), "error blue shifting image", xsink);
}

void QoreMagickImage::reduceNoise(double radius, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
#ifdef HAVE_MAGICK_REDUCE_NOISE_IMAGE
    checkOpResult(MagickReduceNoiseImage(wand, radius), "error reducing noise", xsink);
#else
    // MagickReduceNoiseImage was removed in ImageMagick 7.1+; use MagickStatisticImage instead
    checkOpResult(MagickStatisticImage(wand, NonpeakStatistic, static_cast<size_t>(radius),
                             static_cast<size_t>(radius)), "error reducing noise", xsink);
#endif
}

void QoreMagickImage::waveletDenoise(double threshold, double softness, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    // as in WaveletDenoiseImage()
    NewImages images(GetImageFromMagickWand(wand));
    images.add(images.columns, images.rows);
    images.addWork(4 * sizeof(float));
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickWaveletDenoiseImage(wand, threshold, softness), "error wavelet denoising", xsink);
}

// --- Composite ---

void QoreMagickImage::composite(QoreMagickImage* source, const char* op, int64 x, int64 y,
                                ExceptionSink* xsink) {
    MagickWandHolder pw(cloneSource(*source, xsink), DestroyMagickWand);
    if (!pw) {
        return;
    }
    ImageCallLocker al(lock, monitor);
    CompositeOperator cop = stringToCompositeOp(op, xsink);
    if (*xsink) {
        return;
    }
    checkOpResult(MagickCompositeImage(wand, pw.get(), cop, MagickTrue,
                             static_cast<ssize_t>(x), static_cast<ssize_t>(y)), "error compositing image", xsink);
}

void QoreMagickImage::compositeGravity(QoreMagickImage* source, const char* op,
                                       const char* gravity, ExceptionSink* xsink) {
    MagickWandHolder pw(cloneSource(*source, xsink), DestroyMagickWand);
    if (!pw) {
        return;
    }
    ImageCallLocker al(lock, monitor);
    CompositeOperator cop = stringToCompositeOp(op, xsink);
    if (*xsink) {
        return;
    }
    GravityType gt = stringToGravityType(gravity, xsink);
    if (*xsink) {
        return;
    }
    checkOpResult(MagickCompositeImageGravity(wand, pw.get(), cop, gt), "error compositing image with gravity", xsink);
}

// --- Drawing ---

void QoreMagickImage::annotate(const char* text, double x, double y, double angle,
                               const char* font, double font_size, const char* fill_color,
                               const char* stroke_color, ExceptionSink* xsink) {
    // a font file is the calling code's input: checked before anything is drawn; a font or text that ImageMagick
    // renders with Ghostscript or an X server is refused for restricted code (module-imagemagick#13)
    if (checkFontRenderer(font, true, untrusted, xsink) || checkFontAccess(font, xsink)) {
        return;
    }
    ImageCallLocker al(lock, monitor);
    DrawingWandHelper dw;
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
    // text gives a gray image colors, and an image without an alpha channel one
    NewImages images(GetImageFromMagickWand(wand), true, true);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickAnnotateImage(wand, dw, x, y, angle, text), "error annotating image", xsink);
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
        int rc = checkFontRenderer(font, text, untrusted, xsink);
        if (font) {
            MagickRelinquishMemory(font);
        }
        if (rc) {
            return;
        }
    }
    ImageCallLocker al(lock, monitor);
    // drawing gives an image without an alpha channel one
    NewImages images(GetImageFromMagickWand(wand), false, true);
    images.addConverted();
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickDrawImage(wand, dw), "error drawing on image", xsink);
}

void QoreMagickImage::border(const char* color, int64 width, int64 height, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw(color);
    NewImages images(GetImageFromMagickWand(wand), pw.get());
    images.add(images.columns + 2.0 * static_cast<double>(width), images.rows + 2.0 * static_cast<double>(height));
    images.addOld(images.columns + 2.0 * static_cast<double>(width), images.rows + 2.0 * static_cast<double>(height));
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickBorderImage(wand, pw, static_cast<size_t>(width), static_cast<size_t>(height),
                          OverCompositeOp), "error adding border", xsink);
}

void QoreMagickImage::frame(const char* color, int64 width, int64 height, int64 inner_bevel,
                            int64 outer_bevel, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw(color);
    // the color of a frame does not give a gray image colors, but its alpha value gives it an alpha channel
    NewImages images(GetImageFromMagickWand(wand), false, hasAlpha(pw.get()));
    images.add(images.columns + 2.0 * static_cast<double>(width), images.rows + 2.0 * static_cast<double>(height));
    images.addOld(images.columns + 2.0 * static_cast<double>(width), images.rows + 2.0 * static_cast<double>(height));
    if (images.check(xsink)) {
        return;
    }
    checkOpResult(MagickFrameImage(wand, pw, static_cast<size_t>(width), static_cast<size_t>(height),
                         static_cast<ssize_t>(inner_bevel), static_cast<ssize_t>(outer_bevel),
                         OverCompositeOp), "error adding frame", xsink);
}

// --- Multi-image ---

bool QoreMagickImage::hasNextImage(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return MagickHasNextImage(wand) == MagickTrue;
}

bool QoreMagickImage::hasPreviousImage(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return MagickHasPreviousImage(wand) == MagickTrue;
}

bool QoreMagickImage::nextImage(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return MagickNextImage(wand) == MagickTrue;
}

bool QoreMagickImage::previousImage(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return MagickPreviousImage(wand) == MagickTrue;
}

void QoreMagickImage::setIteratorIndex(int64 index, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    checkOpResult(MagickSetIteratorIndex(wand, static_cast<ssize_t>(index)), "error setting iterator index", xsink);
}

int64 QoreMagickImage::getIteratorIndex(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    return static_cast<int64>(MagickGetIteratorIndex(wand));
}

void QoreMagickImage::resetIterator(ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    MagickResetIterator(wand);
}

// --- Pixel ---

QoreStringNode* QoreMagickImage::getPixelColor(int64 x, int64 y, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw;
    if (MagickGetImagePixelColor(wand, static_cast<ssize_t>(x), static_cast<ssize_t>(y),
                                 pw) == MagickFalse) {
        checkMagickError(wand, "error getting pixel color", xsink);
        return nullptr;
    }
    return ::getPixelColor(pw);
}

void QoreMagickImage::setPixelColor(int64 x, int64 y, const char* color, ExceptionSink* xsink) {
    ImageCallLocker al(lock, monitor);
    PixelWandHelper pw(color);
    checkOpResult(MagickSetImagePixelColor(wand, static_cast<ssize_t>(x), static_cast<ssize_t>(y),
                                 pw), "error setting pixel color", xsink);
}
