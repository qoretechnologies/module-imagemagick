/* -*- mode: c++; indent-tabs-mode: nil -*- */
/** @file QoreMagickImage.h QoreMagickImage class header */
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

#ifndef _QORE_IMAGEMAGICK_QOREMAGICKIMAGE_H
#define _QORE_IMAGEMAGICK_QOREMAGICKIMAGE_H

#include "imagemagick-module.h"
#include "ImageMagickHelper.h"
#include "ImageMemory.h"

#include <atomic>

//! QoreMagickImage - private data class for MagickImage Qore class
/** This class wraps a MagickWand* and is thread-safe: an object handles one call at a time.
    Each instance owns its own MagickWand.
*/
class QoreMagickImage : public AbstractPrivateData {
public:
    //! Constructor from file path
    /** @param untrusted true if the file comes from an untrusted source: the object uses only some formats then,
        whatever the calling code may use
    */
    DLLLOCAL QoreMagickImage(const char* path, ExceptionSink* xsink, bool untrusted = false);

    //! Constructor from binary data
    /** @param untrusted true if the data comes from an untrusted source, as above
    */
    DLLLOCAL QoreMagickImage(const BinaryNode* data, ExceptionSink* xsink, bool untrusted = false);

    //! Constructor from binary data with explicit format
    DLLLOCAL QoreMagickImage(const BinaryNode* data, const char* format, ExceptionSink* xsink);

    //! Constructor for blank image
    DLLLOCAL QoreMagickImage(size_t width, size_t height, const char* background, ExceptionSink* xsink);

    //! Copy constructor (clone wand)
    DLLLOCAL QoreMagickImage(const QoreMagickImage& old, ExceptionSink* xsink);

    //! Destructor
    DLLLOCAL virtual ~QoreMagickImage();

    //! Raises an exception if the last call was stopped (cancelled, or the time limit was reached)
    /** @return true if an exception was raised
    */
    DLLLOCAL bool checkStopped(ExceptionSink* xsink);

    //! Checks the result of a MagickWand operation and whether it was stopped
    DLLLOCAL bool checkOpResult(MagickBooleanType ok, const char* context, ExceptionSink* xsink);

    // --- I/O ---
    DLLLOCAL void readFile(const char* path, ExceptionSink* xsink);
    DLLLOCAL void readData(const BinaryNode* data, ExceptionSink* xsink);
    DLLLOCAL void readDataWithFormat(const BinaryNode* data, const char* format, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* pingFile(const char* path, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* pingData(const BinaryNode* data, ExceptionSink* xsink);
    DLLLOCAL void writeFile(const char* path, ExceptionSink* xsink);
    DLLLOCAL void writeFiles(const char* path, bool adjoin, ExceptionSink* xsink);
    DLLLOCAL BinaryNode* toData(ExceptionSink* xsink);
    DLLLOCAL BinaryNode* toDataWithFormat(const char* format, ExceptionSink* xsink);

    // --- Info/Metadata ---
    DLLLOCAL int64 getWidth(ExceptionSink* xsink);
    DLLLOCAL int64 getHeight(ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getFormat(ExceptionSink* xsink);
    DLLLOCAL void setFormat(const char* format, ExceptionSink* xsink);
    DLLLOCAL int64 getDepth(ExceptionSink* xsink);
    DLLLOCAL void setDepth(int64 depth, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getColorspace(ExceptionSink* xsink);
    DLLLOCAL void setColorspace(const char* cs, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getImageType(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* getResolution(ExceptionSink* xsink);
    DLLLOCAL void setResolution(double x, double y, ExceptionSink* xsink);
    DLLLOCAL int64 getCompressionQuality(ExceptionSink* xsink);
    DLLLOCAL void setCompressionQuality(int64 quality, ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* getSignature(ExceptionSink* xsink);
    DLLLOCAL QoreStringNode* identify(ExceptionSink* xsink);
    DLLLOCAL int64 getColors(ExceptionSink* xsink);
    DLLLOCAL int64 getNumberImages(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* getInfo(ExceptionSink* xsink);

    // --- Properties/Profiles ---
    DLLLOCAL QoreStringNode* getProperty(const char* name, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* getProperties(const char* pattern, ExceptionSink* xsink);
    DLLLOCAL void setProperty(const char* name, const char* value, ExceptionSink* xsink);
    DLLLOCAL void deleteProperty(const char* name, ExceptionSink* xsink);
    DLLLOCAL BinaryNode* getProfile(const char* name, ExceptionSink* xsink);
    DLLLOCAL void setProfile(const char* name, const BinaryNode* data, ExceptionSink* xsink);
    DLLLOCAL QoreListNode* getProfileNames(ExceptionSink* xsink);
    DLLLOCAL void strip(ExceptionSink* xsink);

    // --- Resize ---
    DLLLOCAL void resize(int64 width, int64 height, const char* filter, ExceptionSink* xsink);
    DLLLOCAL void scale(int64 width, int64 height, ExceptionSink* xsink);
    DLLLOCAL void thumbnail(int64 width, int64 height, ExceptionSink* xsink);
    DLLLOCAL void adaptiveResize(int64 width, int64 height, ExceptionSink* xsink);
    DLLLOCAL void sample(int64 width, int64 height, ExceptionSink* xsink);
    DLLLOCAL void resample(double x_res, double y_res, const char* filter, ExceptionSink* xsink);
    DLLLOCAL void liquidRescale(int64 width, int64 height, double delta_x, double rigidity,
                                ExceptionSink* xsink);

    // --- Crop ---
    DLLLOCAL void crop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void trim(double fuzz, ExceptionSink* xsink);
    DLLLOCAL void extent(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void chop(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void shave(int64 columns, int64 rows, ExceptionSink* xsink);
    DLLLOCAL void splice(int64 width, int64 height, int64 x, int64 y, ExceptionSink* xsink);

    // --- Transform ---
    DLLLOCAL void rotate(double degrees, const char* background, ExceptionSink* xsink);
    DLLLOCAL void flip(ExceptionSink* xsink);
    DLLLOCAL void flop(ExceptionSink* xsink);
    DLLLOCAL void transpose(ExceptionSink* xsink);
    DLLLOCAL void transverse(ExceptionSink* xsink);
    DLLLOCAL void shear(double x, double y, const char* background, ExceptionSink* xsink);
    DLLLOCAL void deskew(double threshold, ExceptionSink* xsink);
    DLLLOCAL void autoOrient(ExceptionSink* xsink);

    // --- Blur/Sharpen ---
    DLLLOCAL void blur(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void gaussianBlur(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void adaptiveBlur(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void sharpen(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void adaptiveSharpen(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void unsharpMask(double radius, double sigma, double gain, double threshold,
                              ExceptionSink* xsink);
    DLLLOCAL void motionBlur(double radius, double sigma, double angle, ExceptionSink* xsink);
    DLLLOCAL void selectiveBlur(double radius, double sigma, double threshold, ExceptionSink* xsink);
    DLLLOCAL void rotationalBlur(double angle, ExceptionSink* xsink);

    // --- Color ---
    DLLLOCAL void brightnessContrast(double brightness, double contrast, ExceptionSink* xsink);
    DLLLOCAL void gamma(double value, ExceptionSink* xsink);
    DLLLOCAL void level(double black, double gamma_val, double white, ExceptionSink* xsink);
    DLLLOCAL void modulate(double brightness, double saturation, double hue, ExceptionSink* xsink);
    DLLLOCAL void negate(bool gray_only, ExceptionSink* xsink);
    DLLLOCAL void normalize(ExceptionSink* xsink);
    DLLLOCAL void equalize(ExceptionSink* xsink);
    DLLLOCAL void autoGamma(ExceptionSink* xsink);
    DLLLOCAL void autoLevel(ExceptionSink* xsink);
    DLLLOCAL void sigmoidalContrast(bool sharpen, double strength, double midpoint,
                                    ExceptionSink* xsink);
    DLLLOCAL void contrastStretch(double black, double white, ExceptionSink* xsink);
    DLLLOCAL void linearStretch(double black, double white, ExceptionSink* xsink);
    DLLLOCAL void enhance(ExceptionSink* xsink);
    DLLLOCAL void whiteBalance(ExceptionSink* xsink);
    DLLLOCAL void transformColorspace(const char* cs, ExceptionSink* xsink);

    // --- Effects ---
    DLLLOCAL void charcoal(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void edge(double radius, ExceptionSink* xsink);
    DLLLOCAL void emboss(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void oilPaint(double radius, double sigma, ExceptionSink* xsink);
    DLLLOCAL void sketch(double radius, double sigma, double angle, ExceptionSink* xsink);
    DLLLOCAL void solarize(double threshold, ExceptionSink* xsink);
    DLLLOCAL void sepiaTone(double threshold, ExceptionSink* xsink);
    DLLLOCAL void vignette(double radius, double sigma, int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void shadow(double alpha, double sigma, int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void shade(bool gray, double azimuth, double elevation, ExceptionSink* xsink);
    DLLLOCAL void wave(double amplitude, double wavelength, ExceptionSink* xsink);
    DLLLOCAL void swirl(double degrees, ExceptionSink* xsink);
    DLLLOCAL void implode(double amount, ExceptionSink* xsink);
    DLLLOCAL void despeckle(ExceptionSink* xsink);
    DLLLOCAL void posterize(int64 levels, bool dither, ExceptionSink* xsink);
    DLLLOCAL void threshold(double value, ExceptionSink* xsink);
    DLLLOCAL void addNoise(const char* noise_type, double attenuate, ExceptionSink* xsink);
    DLLLOCAL void blueShift(double factor, ExceptionSink* xsink);
    DLLLOCAL void reduceNoise(double radius, ExceptionSink* xsink);
    DLLLOCAL void waveletDenoise(double threshold, double softness, ExceptionSink* xsink);

    // --- Composite ---
    DLLLOCAL void composite(QoreMagickImage* source, const char* op, int64 x, int64 y,
                            ExceptionSink* xsink);
    DLLLOCAL void compositeGravity(QoreMagickImage* source, const char* op, const char* gravity,
                                   ExceptionSink* xsink);

    // --- Drawing ---
    DLLLOCAL void annotate(const char* text, double x, double y, double angle, const char* font,
                           double font_size, const char* fill_color, const char* stroke_color,
                           ExceptionSink* xsink);
    DLLLOCAL void draw(DrawingWand* dw, ExceptionSink* xsink);
    DLLLOCAL void border(const char* color, int64 width, int64 height, ExceptionSink* xsink);
    DLLLOCAL void frame(const char* color, int64 width, int64 height, int64 inner_bevel,
                        int64 outer_bevel, ExceptionSink* xsink);

    // --- Multi-image ---
    DLLLOCAL bool hasNextImage(ExceptionSink* xsink);
    DLLLOCAL bool hasPreviousImage(ExceptionSink* xsink);
    DLLLOCAL bool nextImage(ExceptionSink* xsink);
    DLLLOCAL bool previousImage(ExceptionSink* xsink);
    DLLLOCAL void setIteratorIndex(int64 index, ExceptionSink* xsink);
    DLLLOCAL int64 getIteratorIndex(ExceptionSink* xsink);
    DLLLOCAL void resetIterator(ExceptionSink* xsink);

    // --- Pixel ---
    DLLLOCAL QoreStringNode* getPixelColor(int64 x, int64 y, ExceptionSink* xsink);
    DLLLOCAL void setPixelColor(int64 x, int64 y, const char* color, ExceptionSink* xsink);

private:
    MagickWand* wand;

    //! true if the image comes from an untrusted source: only some formats are read and written then
    bool untrusted = false;
    mutable QoreThreadLock lock;
    //! Stops a call that is cancelled or reaches the time limit
    ImageMonitor monitor;
    //! What the images need beside their pixels
    ImageAccount account;
    //! The size of \c account when all was counted last
    size_t counted_size = 0;

    //! Counts the memory for a property or a profile, if a sandbox with a memory limit governs the calling code
    /** The lock must be held

        @return 0 for OK, -1 if an exception was raised
    */
    DLLLOCAL int addExtraMemory(size_t bytes, ExceptionSink* xsink);

    //! Checks if an image of the given size with the channels of the current one fits into the memory limit of a sandbox
    /** The lock must be held; the memory is not allocated, as ImageMagick does this for the pixels when it needs them

        @return 0 if it fits, -1 if an exception was raised
    */
    DLLLOCAL int checkNewSize(double width, double height, ExceptionSink* xsink);

    //! Returns a copy of the wand, which the caller destroys; takes the lock
    DLLLOCAL MagickWand* cloneWand() const;

    //! Returns a copy of the images of another object for a call of this object, whose time counts for it then
    /** The lock of this object must not be held: the source can be the same object

        @return nullptr if an exception was raised
    */
    DLLLOCAL MagickWand* cloneSource(const QoreMagickImage& source, ExceptionSink* xsink);

    //! Sets the monitor for the wand and its images and starts the time of the call
    DLLLOCAL void setupProgressMonitor();

    //! Adds the images that the given wand decoded to this image (module-imagemagick#13)
    /** @return 0 if the images were added, -1 if an exception was raised
    */
    DLLLOCAL int addImages(MagickWand* pw, ExceptionSink* xsink);

    //! Refuses an output format that ImageMagick writes with an external program, for restricted calling code
    /** The format is decided as ImageMagick decides it: from the file name, else from the format of the wand (set by
        an explicit read format), else from the format of the images that are written; the lock must be held

        @param path the file that the image is written to, if any
        @param all true if all images are written
        @param rule the rule for the formats of the call

        @return 0 if the format can be used, -1 if an exception was raised
    */
    DLLLOCAL int checkOutputFormat(const char* path, bool all, FormatRule rule, ExceptionSink* xsink);

    //! Checks the names of the files that writeFiles() makes if each image gets its own, for a sandbox
    /** The lock must be held

        @return 0 if they can be written, -1 if an exception was raised
    */
    DLLLOCAL int checkNumberedFiles(const char* path, bool adjoin, ExceptionSink* xsink);

    //! Sets the format of the current image; the lock must be held
    /** @return 0 for OK, -1 if an exception was raised: ImageMagick does not know the format
    */
    DLLLOCAL int setImageFormat(const char* format, ExceptionSink* xsink);

    //! Refuses an image with a montage directory (read from MIFF data), for restricted calling code
    /** The lock must be held

        @return 0 if no image has a directory, -1 if an exception was raised
    */
    DLLLOCAL int checkNoDirectory(FormatRule rule, ExceptionSink* xsink);

    //! Returns the rule for the formats of a call of this object
    DLLLOCAL FormatRule getFormatRule() const;
};

#endif // _QORE_IMAGEMAGICK_QOREMAGICKIMAGE_H
