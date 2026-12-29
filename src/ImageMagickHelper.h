/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file ImageMagickHelper.h ImageMagick helper utilities */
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

#ifndef _QORE_IMAGEMAGICK_HELPER_H
#define _QORE_IMAGEMAGICK_HELPER_H

#include "imagemagick-module.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

//! The time limit for one call that decodes, processes or encodes images in milliseconds
/** This is the default
*/
#define IM_DEFAULT_TIME_LIMIT 120000

//! Sets the module's limits for the whole process; called once when the module is initialized
/** A limit is only ever lowered: one that is lower already (from the security policy) stays, and so does one that is set
    in the environment (\c MAGICK_MEMORY_LIMIT etc)
*/
DLLLOCAL void setResourceLimits();

//! Returns the time limit for one call in milliseconds
DLLLOCAL int64 getTimeLimit();

//! Sets the time limit for one call in milliseconds for the whole process; a lower one of the security policy stays
DLLLOCAL void setTimeLimit(int64 ms);

//! Watches the calls of a wand: it is the progress monitor of the wand and its images
/** ImageMagick calls the monitor while it works, also in threads of its own; the call is stopped when the calling
    code is cancelled or the time limit for one call is reached.

    ImageMagick's own time limit counts from the creation of an image, also for calls on it that come later, so it does
    not fit images that are kept.
*/
class ImageMonitor {
public:
    //! Starts a call: the time counts from here
    DLLLOCAL void start();

    //! Sets the monitor for images that are read with the settings
    DLLLOCAL void attach(ImageInfo* info);

    //! Sets the monitor for the wand and the images in it
    DLLLOCAL void attach(MagickWand* wand);

    //! Returns false if the call must stop; for steps that ImageMagick doesn't report
    DLLLOCAL bool proceed();

    //! Raises an exception if the call was stopped
    /** ImageMagick can report success for a call that was stopped, so this must also be called after a success

        @return true if an exception was raised
    */
    DLLLOCAL bool check(ExceptionSink* xsink);

    //! Stops the call as the sandbox has no memory for it; called in the thread of the call
    /** @param xsink the exception, which check() raises
    */
    DLLLOCAL void refuse(ExceptionSink& xsink);

    DLLLOCAL ImageMonitor() = default;
    DLLLOCAL ~ImageMonitor();

private:
    //! why the call was stopped
    enum : int { None = 0, Cancelled = 1, Expired = 2, Refused = 3 };

    //! the exception for memory that was refused
    ExceptionSink refusal;

    std::atomic<int> stopped{None};
    //! the end of the call's time in milliseconds
    std::atomic<int64> deadline{0};
    //! the time limit of the call in milliseconds
    std::atomic<int64> limit{0};

    //! The callback
    static MagickBooleanType callback(const char* tag, const MagickOffsetType offset, const MagickSizeType size,
        void* client_data);
};

//! RAII wrapper for temporary PixelWand objects
class PixelWandHelper {
public:
    DLLLOCAL PixelWandHelper() : pw(NewPixelWand()) {}

    DLLLOCAL PixelWandHelper(const char* color) : pw(NewPixelWand()) {
        if (pw) {
            PixelSetColor(pw, color);
        }
    }

    DLLLOCAL ~PixelWandHelper() {
        if (pw) {
            DestroyPixelWand(pw);
        }
    }

    DLLLOCAL PixelWand* get() const { return pw; }
    DLLLOCAL operator PixelWand*() const { return pw; }

    // Non-copyable
    PixelWandHelper(const PixelWandHelper&) = delete;
    PixelWandHelper& operator=(const PixelWandHelper&) = delete;

private:
    PixelWand* pw;
};

//! RAII wrapper for temporary DrawingWand objects
class DrawingWandHelper {
public:
    DLLLOCAL DrawingWandHelper() : dw(NewDrawingWand()) {}

    //! Takes over the given wand
    DLLLOCAL explicit DrawingWandHelper(DrawingWand* dw) : dw(dw) {}

    DLLLOCAL ~DrawingWandHelper() {
        if (dw) {
            DestroyDrawingWand(dw);
        }
    }

    DLLLOCAL operator DrawingWand*() const { return dw; }

    DrawingWandHelper(const DrawingWandHelper&) = delete;
    DrawingWandHelper& operator=(const DrawingWandHelper&) = delete;

private:
    DrawingWand* dw;
};

//! Returns the greatest number of images that are read from one file or value
DLLLOCAL MagickSizeType getImageCountLimit();

//! Raises an exception if there are more images than can be read from one file or value
/** @return 0 if the images can be read, -1 if \c IMAGEMAGICK-LIMIT-ERROR was raised
*/
DLLLOCAL int checkImageCount(MagickSizeType count, ExceptionSink* xsink);

//! The greatest size of the text, the profiles and the other data beside the pixels in one value, in bytes
#define IM_METADATA_LIMIT (32 * 1024 * 1024)

//! The highest number of comments in PNM data, and of comments and profile segments in JPEG data, in one value
/** For each of them, ImageMagick goes over all of the text or the profile that it collected before
*/
#define IM_METADATA_PARTS 2000

class ImageMonitor;

//! Raises an exception if the data beside the pixels in PNG, MNG, JNG, TIFF, JPEG or PNM data exceeds a limit
/** ImageMagick's limits don't count it: compressed text in a PNG can be a thousand times as large as the data, and all
    images in a TIFF can name the same profile.  PNG, MNG and JNG data is found wherever it is in the given data, as
    other formats can hold it, too.  In TIFF data, what is named only once is not counted, and the number of images is
    checked, too.  JPEG and PNM data can have many small comments and profile segments, and ImageMagick goes over all of
    the text or the profile that it collected before for each of them, so their number is limited (\c IM_METADATA_PARTS)

    @param data the data
    @param len the size of the data
    @param monitor stops the check; its time must have been started
    @param xsink exception sink

    @return 0 if the data can be decoded, -1 if \c IMAGEMAGICK-LIMIT-ERROR or the exception of a stopped call was raised
*/
DLLLOCAL int checkMetadata(const void* data, size_t len, ImageMonitor& monitor, ExceptionSink* xsink);

//! Raises an exception for an error of ImageMagick; the error is cleared
/** @return true if an error was found
*/
DLLLOCAL bool checkMagickError(ExceptionInfo* ex, const char* context, ExceptionSink* xsink);

//! Check for MagickWand errors and raise Qore exceptions
/** @param wand the MagickWand to check
    @param context description of the operation for error messages
    @param xsink exception sink
    @return true if an error was found
*/
DLLLOCAL bool checkMagickError(MagickWand* wand, const char* context, ExceptionSink* xsink);

//! Check for DrawingWand errors and raise Qore exceptions
DLLLOCAL bool checkDrawingError(DrawingWand* wand, const char* context, ExceptionSink* xsink);

//! Convert string to FilterType
DLLLOCAL FilterType stringToFilterType(const char* str, ExceptionSink* xsink);

//! Convert FilterType to string
DLLLOCAL const char* filterTypeToString(FilterType ft);

//! Convert string to GravityType
DLLLOCAL GravityType stringToGravityType(const char* str, ExceptionSink* xsink);

//! Convert GravityType to string
DLLLOCAL const char* gravityTypeToString(GravityType gt);

//! Convert string to ColorspaceType
DLLLOCAL ColorspaceType stringToColorspaceType(const char* str, ExceptionSink* xsink);

//! Convert ColorspaceType to string
DLLLOCAL const char* colorspaceTypeToString(ColorspaceType cs);

//! Convert string to CompositeOperator
DLLLOCAL CompositeOperator stringToCompositeOp(const char* str, ExceptionSink* xsink);

//! Convert CompositeOperator to string
DLLLOCAL const char* compositeOpToString(CompositeOperator op);

//! Convert string to NoiseType
DLLLOCAL NoiseType stringToNoiseType(const char* str, ExceptionSink* xsink);

//! Convert NoiseType to string
DLLLOCAL const char* noiseTypeToString(NoiseType nt);

//! Convert ImageType to string
DLLLOCAL const char* imageTypeToString(ImageType it);

//! Get a color string from a PixelWand
DLLLOCAL QoreStringNode* getPixelColor(PixelWand* pw);

#ifdef QORE_HAVE_CALLER_AMBIENT_PREDICATES
//! the paths, fonts and data that a lent object gives are decided with the code that it was lent to
#define IM_LENT_PATH_CHECKS_VAL true
#else
#define IM_LENT_PATH_CHECKS_VAL false
#endif

//! Returns true if the calling code is restricted from any of the given functional domains
/** A method of an object that unrestricted code (the host) created and lent to restricted code runs with what the
    object lends (a capability frame): the code that the object was lent to decides
    (qore_caller_lent_to_restricts_domain(); module-imagemagick#10).  With a %Qore without that function
    (\c QORE_HAVE_CALLER_AMBIENT_PREDICATES is not defined), only the calling code decides
    (qore_caller_restricts_domain()) if \a always is true, and false is returned otherwise: the methods with the
    \c FILESYSTEM functional domain are refused for restricted calling code when they are called

    @param domain the functional domains (\c QDOM_*)
    @param always true for a value that a method without the domain takes (such as a font that names a file)
*/
DLLLOCAL bool callerRestricts(int64 domain, bool always);

//! Refuses a file path that a method with the \c FILESYSTEM functional domain is given, for restricted code
/** For the code that a host-created object was lent to (see callerRestricts()), as such code cannot call the method
    itself

    @return 0 if the path can be used, -1 if \c PERMISSION-DENIED was raised
*/
DLLLOCAL int checkCallerPath(const char* path, ExceptionSink* xsink);

//! Refuses a font or font family name that would break out of the quoted name in an ImageMagick drawing script
/** @return 0 if the name can be used, -1 if \c IMAGEMAGICK-ERROR was raised
*/
DLLLOCAL int checkFontName(const char* font, const char* what, ExceptionSink* xsink);

//! Why only some formats are used in a call
enum FormatRule {
    //! all formats are used
    FR_NONE,
    //! the image comes from an untrusted source (MagickImage::loadUntrustedData(), MagickImage::loadUntrustedFile())
    FR_IMAGE,
    //! the calling code is restricted from formats (callerRestrictsFormats())
    FR_CALLER,
};

//! Refuses a font that names a file if the calling code may not read the file
/** ImageMagick reads a font that names an existing file as that file, before it looks the name up among the
    registered fonts, and \c "@" introduces a file.  A font that starts with \c "@" or \c "~" or contains a path
    separator is the calling code's input: it is refused if that code is restricted from the \c FILESYSTEM functional
    domain, and it is checked with the file-system policy of a sandbox that governs the code.  Any other name is only
    looked up among the registered fonts if that code may not read a file with this name, and the result does not
    depend on such a file.  A font with a quote, a backslash or a control character is refused for all callers
    (checkFontName()).

    @param font the font; changed to the font to use: a registered font's file, or an empty string for the default font
    @param xsink exceptions are raised here

    @return 0 if the font can be used, -1 if an exception was raised
*/
DLLLOCAL int checkFontAccess(const char*& font, ExceptionSink* xsink);

//! Refuses, for restricted calling code, a file name whose ImageMagick syntax selects a format or opens another file
/** Called for code that a sandbox governs or that is restricted from formats (callerRestrictsFormats()), and for an
    image from an untrusted source: a coder prefix (\c "png:file"), a list file (\c "@file"), a scene or size suffix
    (\c "file[0]"), a \c "%" escape, and the names of standard input and output (\c "-") and of a command (\c "|cmd")

    @return 0 if the name can be used, -1 if \c FILESYSTEM-ACCESS-DENIED (FR_CALLER) or \c IMAGEMAGICK-FORMAT-ERROR
    (FR_IMAGE) was raised
*/
DLLLOCAL int checkMagickFileName(const char* path, FormatRule rule, ExceptionSink* xsink);

//! the functional domains whose restriction makes the calling code restricted from formats that ImageMagick decodes
//! with external programs or whose data names other files (module-imagemagick#13)
#define IM_DECODE_RESTRICTED_DOMAINS (QDOM_FILESYSTEM | QDOM_NETWORK | QDOM_EXTERNAL_PROCESS | QDOM_PROCESS)

//! Returns true if the calling code may not use formats that ImageMagick decodes or encodes with an external program
//! or whose data names other files
/** True if a sandbox governs the calling code or if that code (also the code that a host-created object was lent
    to; see callerRestricts()) is restricted from the \c FILESYSTEM, \c NETWORK, \c EXTERNAL_PROCESS or
    \c PROCESS_CONTROL functional domain

    @param sandboxed true if a sandbox governs the calling code
*/
DLLLOCAL bool callerRestrictsFormats(bool sandboxed);

//! Returns true if ImageMagick knows the format
DLLLOCAL bool isKnownFormat(const char* format);

//! Returns the format that ImageMagick decodes the given data in
/** The format is decided as ImageMagick decides it: an explicit format that ImageMagick knows is used as it is;
    without one, or with one that it does not know (which ImageMagick ignores), the format is detected from the data
    and, for data read from a file, from the file name's extension (SetImageInfo())

    @param data the data, which must not be empty
    @param len the size of the data
    @param format the explicit format, if any
    @param path the path of the file that the data was read from, if any; it must have no ImageMagick file name
    syntax (checkMagickFileName())

    @return the name of the format, or an empty string if it cannot be determined
*/
DLLLOCAL std::string getDecodeFormat(const void* data, size_t len, const char* format, const char* path);

//! Returns true for the formats HEIC, HEIF, AVIF and AVCI
/** @param magick the format that the data is decoded in, as returned by getDecodeFormat()
*/
DLLLOCAL bool isHeifFormat(const char* magick);

//! Refuses, for restricted calling code, a format that is not one of those that are decoded for such code
/** Only formats whose decoders read no other files, run no other programs and are bounded by the module's limits are
    decoded for such code: PNG, JPEG, GIF, WebP, TIFF, BMP, icons, HEIC, AVIF, PNM and TGA.  They are refused, too, if
    ImageMagick has no decoder of its own for them or if a delegate is configured for their coder

    @param magick the format, as returned by getDecodeFormat()

    @param rule why the format is checked: FR_CALLER or FR_IMAGE

    @return 0 if the format can be decoded, -1 if \c PERMISSION-DENIED (FR_CALLER), \c IMAGEMAGICK-FORMAT-ERROR
    (FR_IMAGE) or \c IMAGEMAGICK-ERROR (no format) was raised
*/
DLLLOCAL int checkDecodeFormat(const char* magick, FormatRule rule, ExceptionSink* xsink);

//! Refuses an output format that is not in the list of those that are written
/** @param magick the format
    @param what what has given the format, for the message
    @param rule why the format is checked: FR_CALLER or FR_IMAGE

    @return 1 if ImageMagick writes this format, 0 if there is no such format or no encoder for it, so that ImageMagick
    looks for another one, -1 if \c PERMISSION-DENIED (FR_CALLER) or \c IMAGEMAGICK-FORMAT-ERROR
    (FR_IMAGE) was raised
*/
DLLLOCAL int checkEncodeFormat(const char* magick, const char* what, FormatRule rule, ExceptionSink* xsink);

//! Reads a regular file into memory
/** @return 0 if the file was read, -1 if an exception was raised
*/
DLLLOCAL int readRegularFile(const char* path, std::vector<unsigned char>& buf, ExceptionSink* xsink);

//! Destroys an ImageInfo when it goes out of scope (the blob is not freed)
class ImageInfoHolder {
public:
    DLLLOCAL ImageInfoHolder() : info(AcquireImageInfo()) {
    }

    DLLLOCAL ~ImageInfoHolder() {
        if (info) {
            // the blob is the caller's
            SetImageInfoBlob(info, nullptr, 0);
            DestroyImageInfo(info);
        }
    }

    DLLLOCAL ImageInfo* operator->() const {
        return info;
    }

    DLLLOCAL ImageInfo* get() const {
        return info;
    }

    ImageInfoHolder(const ImageInfoHolder&) = delete;
    ImageInfoHolder& operator=(const ImageInfoHolder&) = delete;

private:
    ImageInfo* info;
};

//! Destroys an ExceptionInfo when it goes out of scope
class ExceptionInfoHolder {
public:
    DLLLOCAL ExceptionInfoHolder() : ex(AcquireExceptionInfo()) {
    }

    DLLLOCAL ~ExceptionInfoHolder() {
        if (ex) {
            DestroyExceptionInfo(ex);
        }
    }

    DLLLOCAL ExceptionInfo* get() const {
        return ex;
    }

    ExceptionInfoHolder(const ExceptionInfoHolder&) = delete;
    ExceptionInfoHolder& operator=(const ExceptionInfoHolder&) = delete;

private:
    ExceptionInfo* ex;
};

//! Returns true if ImageMagick was built with FreeType
DLLLOCAL bool haveFreetype();

//! Refuses, for restricted calling code, a font that ImageMagick renders with Ghostscript or an X server
/** A font whose name starts with \c "^" (Ghostscript) or \c "-" (X server), or any text if ImageMagick was built
    without FreeType (it then renders all text with Ghostscript); the calling code is restricted as for
    callerRestrictsFormats()

    @param font the font, if any
    @param text true if text is rendered (else only the font's name is checked)
    @param untrusted true if the image that is drawn on comes from an untrusted source

    @return 0 if the font can be used, -1 if \c PERMISSION-DENIED (the calling code is restricted) or
    \c IMAGEMAGICK-FORMAT-ERROR (the image) was raised
*/
DLLLOCAL int checkFontRenderer(const char* font, bool text, bool untrusted, ExceptionSink* xsink);

//! Destroys a MagickWand when it goes out of scope
typedef std::unique_ptr<MagickWand, MagickWand* (*)(MagickWand*)> MagickWandHolder;

#endif // _QORE_IMAGEMAGICK_HELPER_H
