#include "pixels.h"

#include "ljpeg.h"

#include <QCoreApplication>
#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <QtEndian>
#include <algorithm>
#include <climits>
#include <cstring>
#include <cmath>

namespace {

const QString Jpeg = "jpeg_pipe", JpegLs = "jpegls_pipe", Jpeg2000 = "j2k_pipe";

// Which ffmpeg demuxer reads a compressed transfer syntax, if any does.
QString demuxerFor(const QString &uid) {
    static const QHash<QString, QString> demuxers{
        {"1.2.840.10008.1.2.4.50", Jpeg},     {"1.2.840.10008.1.2.4.51", Jpeg},
        {"1.2.840.10008.1.2.4.57", Jpeg},     {"1.2.840.10008.1.2.4.70", Jpeg},
        {"1.2.840.10008.1.2.4.80", JpegLs},   {"1.2.840.10008.1.2.4.81", JpegLs},
        {"1.2.840.10008.1.2.4.90", Jpeg2000}, {"1.2.840.10008.1.2.4.91", Jpeg2000},
        {"1.2.840.10008.1.2.4.92", Jpeg2000}, {"1.2.840.10008.1.2.4.93", Jpeg2000},
        {"1.2.840.10008.1.2.4.201", Jpeg2000}, {"1.2.840.10008.1.2.4.202", Jpeg2000},
        {"1.2.840.10008.1.2.4.203", Jpeg2000},
    };
    return demuxers.value(uid);
}

bool isRle(const QString &uid) { return uid == "1.2.840.10008.1.2.5"; }

// The transfer syntaxes whose pictures come back nearly, not exactly, as
// they went in: JPEG's lossy processes, near-lossless JPEG-LS, and the
// JPEG 2000 ones that aren't "lossless only".
bool isLossy(const QString &uid) {
    static const QList<QString> lossy{"1.2.840.10008.1.2.4.50", "1.2.840.10008.1.2.4.51", "1.2.840.10008.1.2.4.81",
                                      "1.2.840.10008.1.2.4.91", "1.2.840.10008.1.2.4.93", "1.2.840.10008.1.2.4.203"};
    return lossy.contains(uid);
}

QString ffmpeg() {
    static const QString path = QStandardPaths::findExecutable("ffmpeg");
    return path;
}

Frame failed(const QString &error, const QString &detail = {}) {
    Frame frame;
    frame.error = error;
    frame.detail = detail;
    return frame;
}

// A picture Qt can't hold in one piece (its images stop at 2 GB), however
// much of it the file has.
Frame tooBig(int width, int height) {
    return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"),
                  QStringLiteral("%1 × %2").arg(width).arg(height));
}

quint8 clamp8(double v) { return quint8(std::clamp(v, 0.0, 255.0) + 0.5); }

void ybrToRgb(int y, int cb, int cr, uchar *out) {
    out[0] = clamp8(y + 1.402 * (cr - 128));
    out[1] = clamp8(y - 0.344136 * (cb - 128) - 0.714136 * (cr - 128));
    out[2] = clamp8(y + 1.772 * (cb - 128));
}

// YBR_PARTIAL: studio range, black at 16 and white at 235. PS3.3 C.7.6.3.1.2.
void ybrPartialToRgb(int y, int cb, int cr, uchar *out) {
    const double yy = 1.1644 * (y - 16);
    out[0] = clamp8(yy + 1.5960 * (cr - 128));
    out[1] = clamp8(yy - 0.3918 * (cb - 128) - 0.8130 * (cr - 128));
    out[2] = clamp8(yy + 2.0172 * (cb - 128));
}

void ybr(const QString &photometric, int y, int cb, int cr, uchar *out) {
    if (photometric.contains("PARTIAL"))
        ybrPartialToRgb(y, cb, cr, out);
    else
        ybrToRgb(y, cb, cr, out);
}

// Palette colour: stored values index three lookup tables.
Frame applyPalette(const Frame &indices, const DicomFile &file) {
    QList<QList<double>> descriptors;
    QList<QByteArray> tables;
    for (auto [d, t] : {std::pair{Tag::RedPaletteDescriptor, Tag::RedPaletteData},
                        std::pair{Tag::GreenPaletteDescriptor, Tag::GreenPaletteData},
                        std::pair{Tag::BluePaletteDescriptor, Tag::BluePaletteData}}) {
        const auto *table = file.element(t);
        descriptors << file.numbers(d);
        tables << (table ? table->value : QByteArray());
    }
    for (int c = 0; c < 3; ++c)
        if (descriptors[c].size() < 3 || tables[c].isEmpty())
            return failed(QT_TRANSLATE_NOOP("dicolens", "This palette colour image has no palette"));

    Frame out;
    out.width = indices.width;
    out.height = indices.height;
    out.color = QImage(out.width, out.height, QImage::Format_RGB888);
    if (out.color.isNull())
        return tooBig(out.width, out.height);
    for (int y = 0; y < out.height; ++y) {
        uchar *line = out.color.scanLine(y);
        for (int x = 0; x < out.width; ++x) {
            const int index = indices.stored(x, y);
            for (int c = 0; c < 3; ++c) {
                // Zero entries means 65536; a count below one is no table.
                const int entries = descriptors[c][0] == 0 ? 65536 : std::clamp(toInt(descriptors[c][0]), 1, 65536);
                const qint64 firstMapped = toInt(descriptors[c][1]);
                const int bits = toInt(descriptors[c][2]);
                const int i = int(std::clamp<qint64>(index - firstMapped, 0, entries - 1));
                const QByteArray &t = tables[c];
                int v = 0;
                if (bits <= 8 && t.size() >= entries)
                    v = uchar(t[i]);
                else if (2 * i + 1 < t.size())
                    v = (file.littleEndian() ? qFromLittleEndian<quint16>(t.constData() + 2 * i)
                                             : qFromBigEndian<quint16>(t.constData() + 2 * i))
                        >> 8;
                line[3 * x + c] = uchar(v);
            }
        }
    }
    return out;
}

// Grey samples from a decoder into a frame. Codestreams hold the stored
// bit pattern; signed values are told apart by the top stored bit, as in
// uncompressed data. A decoder that shifted signed samples up to make them
// unsigned says by how much in levelShift.
//
// Bits above the stored ones aren't the picture's, and are masked off. But
// a lossy codestream is deeper than the values in it as often as not (ten
// bits of X-ray in a 12-bit JPEG), and comes back a little off: a white of
// 1023 as 1024, which masked would be 0, a black speck in the white. Those
// are held at the ends of the stored range instead.
Frame monoFrame(const ImageFormat &format, qint64 pixels, int levelShift, bool lossy, auto sampleAt) {
    const int bits = std::clamp(format.bitsStored, 1, 16);
    const quint32 mask = bits >= 16 ? 0xFFFF : (1u << bits) - 1;
    const int top = levelShift ? (1 << (bits - 1)) - 1 : int(mask), bottom = levelShift ? -(1 << (bits - 1)) : 0;
    // (Signed values in a stream that doesn't know they are signed have no
    // ends to hold them at: a pattern past the top bit is a negative value.)
    const bool hold = lossy && (levelShift || !format.isSigned);
    Frame frame;
    frame.width = format.columns;
    frame.height = format.rows;
    frame.mono.resize(pixels);
    frame.isSigned = format.isSigned;
    for (qint64 i = 0; i < pixels; ++i) {
        const int value = int(sampleAt(i)) - levelShift;
        quint32 v = quint32(hold ? std::clamp(value, bottom, top) : value);
        v &= mask;
        if (format.isSigned && bits < 16 && (v & (1u << (bits - 1))))
            v |= ~mask;
        frame.mono[i] = quint16(v);
    }
    frame.slope = format.slope;
    frame.intercept = format.intercept;
    frame.inverted = format.photometric == "MONOCHROME1";
    return frame;
}

// The sample precision a codestream declares: JPEG 2000 in its SIZ
// segment (with whether samples are signed), JPEG and JPEG-LS in their
// start-of-frame. Zero when it can't be found.
int codestreamPrecision(const QByteArray &codestream, const QString &demuxer, bool *isSigned) {
    const auto *p = reinterpret_cast<const uchar *>(codestream.constData());
    const qint64 size = codestream.size();
    *isSigned = false;
    if (demuxer == Jpeg2000) {
        const qint64 siz = codestream.indexOf("\xFF\x51");
        if (siz < 0 || siz + 41 > size)
            return 0;
        *isSigned = p[siz + 40] & 0x80;
        return (p[siz + 40] & 0x7F) + 1;
    }
    for (qint64 i = 2; i + 4 < size;) {
        if (p[i] != 0xFF) {
            ++i;
            continue;
        }
        const uchar marker = p[i + 1];
        const bool frame = (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) ||
                           marker == 0xF7;
        if (frame)
            return p[i + 4];
        if (marker == 0xDA || marker == 0xD9)
            return 0;
        if (marker == 0xD8 || marker == 0xFF || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            i += marker == 0xFF ? 1 : 2;
            continue;
        }
        i += 2 + ((p[i + 2] << 8) | p[i + 3]);
    }
    return 0;
}

// Whether a JPEG's three components are red, green and blue as they stand,
// in a file that says its picture is RGB. ffmpeg takes a JPEG's components
// for Y, Cb and Cr unless the stream itself says otherwise (an Adobe marker,
// or components named R, G, B), and turns them into colours that were never
// there. A JFIF stream is YCbCr by definition, whatever the file says, and
// components at different resolutions are never RGB: those are ffmpeg's to
// convert, as are the streams that say for themselves.
bool jpegStoresRgb(const QByteArray &codestream) {
    const auto *p = reinterpret_cast<const uchar *>(codestream.constData());
    const qint64 size = codestream.size();
    for (qint64 i = 2; i + 4 <= size;) {
        const uchar marker = p[i + 1];
        if (p[i] != 0xFF || marker == 0xFF) {
            ++i;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            i += 2;
            continue;
        }
        const qint64 length = (p[i + 2] << 8) | p[i + 3];
        const uchar *segment = p + i + 4;
        if (length < 2 || i + 2 + length > size)
            return false;
        if (marker == 0xE0 && length >= 7 && std::memcmp(segment, "JFIF", 5) == 0)
            return false;
        if (marker == 0xEE && length >= 14 && std::memcmp(segment, "Adobe", 5) == 0)
            return false;
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            // Eight bits, three components, each an id, its sampling, and
            // its table.
            if (length < 17 || segment[0] != 8 || segment[5] != 3)
                return false;
            const uchar *c = segment + 6;
            if (c[0] == 'R' && c[3] == 'G' && c[6] == 'B')
                return false;
            return c[1] == c[4] && c[1] == c[7];
        }
        if (marker == 0xDA || marker == 0xD9)
            return false;
        i += 2 + length;
    }
    return false;
}

Frame runFfmpeg(const QByteArray &codestream, const QString &demuxer, const ImageFormat &format) {
    if (ffmpeg().isEmpty())
        return failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg isn't installed, and this image needs it"));

    // A decoder that meets something it can't decode (a JPEG-LS scan with
    // its colours interleaved sample by sample, in ffmpeg's) otherwise goes
    // on and hands back a black picture as if it were the file's.
    QStringList arguments{"-v", "error", "-threads", "1", "-err_detect", "explode"};
    if (!demuxer.isEmpty())
        arguments << "-f" << demuxer;
    arguments << "-i" << "-" << "-frames:v" << "1" << "-f" << "rawvideo";
    // Grey images come out in the decoder's own format so 12-bit values
    // aren't stretched to 16; colour is converted to RGB, which also undoes
    // the YCbCr a JPEG keeps colour in. A JPEG that keeps RGB is asked for
    // as the three planes it holds, in whichever of the names ffmpeg has for
    // them unconverted.
    const bool asStored = demuxer == Jpeg && format.samples == 3 && format.photometric == "RGB" && jpegStoresRgb(codestream);
    if (asStored)
        arguments << "-vf" << "format=yuvj444p|yuv444p";
    else if (format.samples > 1)
        arguments << "-pix_fmt" << "rgb24";
    arguments << "-";

    QProcess process;
    process.start(ffmpeg(), arguments);
    if (!process.waitForStarted(10000))
        return failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg couldn't be started"), process.errorString());
    process.write(codestream);
    process.closeWriteChannel();
    if (!process.waitForFinished(60000)) {
        process.kill();
        process.waitForFinished(1000);
        return failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg took too long to decode this image"));
    }
    const QByteArray output = process.readAllStandardOutput();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 || output.isEmpty())
        return failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg couldn't decode this image"), QString::fromUtf8(process.readAllStandardError()).trimmed());

    const qint64 pixels = qint64(format.rows) * format.columns;
    Frame frame;
    frame.width = format.columns;
    frame.height = format.rows;
    if (format.samples > 1) {
        if (pixels > output.size() / 3)
            return failed(QT_TRANSLATE_NOOP("dicolens", "The decoded image is smaller than its header says"));
        frame.color = QImage(frame.width, frame.height, QImage::Format_RGB888);
        if (frame.color.isNull())
            return tooBig(frame.width, frame.height);
        for (int y = 0; y < frame.height; ++y) {
            uchar *line = frame.color.scanLine(y);
            if (!asStored) {
                std::memcpy(line, output.constData() + qint64(y) * frame.width * 3, frame.width * 3);
                continue;
            }
            const auto *plane = reinterpret_cast<const uchar *>(output.constData()) + qint64(y) * frame.width;
            for (int x = 0; x < frame.width; ++x)
                for (int c = 0; c < 3; ++c)
                    line[3 * x + c] = plane[c * pixels + x];
        }
        return frame;
    }

    int bytes = 0;
    if (output.size() == pixels)
        bytes = 1;
    else if (output.size() == pixels * 2)
        bytes = 2;
    else
        return failed(QT_TRANSLATE_NOOP("dicolens", "The decoded image is a different size than its header says"));

    // ffmpeg widens samples to its output's depth: a 12-bit codestream
    // comes back in 16 bits, shifted up (JPEG 2000) or with its top bits
    // repeated below (JPEG-LS); shifting down undoes either exactly. Its
    // JPEG decoder is left as it is unless the values can't be the
    // codestream's own. Signed JPEG 2000 comes back offset by half its
    // range.
    const auto *p = reinterpret_cast<const uchar *>(output.constData());
    bool signedSamples = false;
    const int depth = bytes * 8;
    // A precision deeper than what came back (JPEG 2000 may say up to 38
    // bits) says nothing about these samples.
    int precision = codestreamPrecision(codestream, demuxer, &signedSamples);
    if (precision > depth)
        precision = 0;
    int down = 0;
    if (precision > 0 && precision < depth) {
        down = depth - precision;
        if (demuxer == Jpeg) {
            int high = 0;
            for (qint64 i = 0; i < pixels; ++i)
                high = std::max<int>(high, bytes == 1 ? p[i] : qFromLittleEndian<quint16>(p + 2 * i));
            if (high < (1 << precision))
                down = 0;
        }
    }
    const int shift = demuxer == Jpeg2000 && signedSamples && precision > 0 ? 1 << (precision - 1) : 0;
    const bool lossy = isLossy(format.transferSyntax);
    if (bytes == 1)
        return monoFrame(format, pixels, shift, lossy, [p, down](qint64 i) { return p[i] >> down; });
    return monoFrame(format, pixels, shift, lossy, [p, down](qint64 i) { return qFromLittleEndian<quint16>(p + 2 * i) >> down; });
}

Frame decodeLossless(const QByteArray &codestream, const ImageFormat &format) {
    LosslessJpeg jpeg;
    QString error;
    bool notLossless = false;
    if (!decodeLosslessJpeg(codestream, jpeg, &error, &notLossless))
        return notLossless ? runFfmpeg(codestream, Jpeg, format) : failed(error);
    if (jpeg.width != format.columns || jpeg.height != format.rows || jpeg.components != format.samples)
        return failed(QT_TRANSLATE_NOOP("dicolens", "The decoded image is a different size than its header says"));
    const qint64 pixels = qint64(jpeg.width) * jpeg.height;
    const quint16 *samples = jpeg.samples.constData();
    if (jpeg.components == 1)
        return monoFrame(format, pixels, 0, false, [samples](qint64 i) { return samples[i]; });
    // Colour is three samples a pixel; two or four aren't a picture to show.
    if (jpeg.components != 3)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This JPEG image's layout isn't supported"));

    Frame frame;
    frame.width = jpeg.width;
    frame.height = jpeg.height;
    frame.color = QImage(jpeg.width, jpeg.height, QImage::Format_RGB888);
    if (frame.color.isNull())
        return tooBig(jpeg.width, jpeg.height);
    const int down = std::max(0, jpeg.precision - 8);
    const bool ybrFull = format.photometric.startsWith("YBR");
    for (int y = 0; y < jpeg.height; ++y) {
        uchar *line = frame.color.scanLine(y);
        for (int x = 0; x < jpeg.width; ++x) {
            const quint16 *s = samples + (qint64(y) * jpeg.width + x) * jpeg.components;
            if (ybrFull)
                ybr(format.photometric, s[0] >> down, s[1] >> down, s[2] >> down, line + 3 * x);
            else
                for (int c = 0; c < 3; ++c)
                    line[3 * x + c] = uchar(std::min(255, s[c] >> down));
        }
    }
    return frame;
}

}

// The bytes one uncompressed frame takes, or 0 for a layout that takes
// none or isn't one: sizes beyond the standard's own (16-bit rows and
// columns, four samples of 64 bits) have no frame to measure.
qint64 ImageFormat::frameBytes() const {
    if (rows <= 0 || columns <= 0 || rows > 65535 || columns > 65535 || samples < 1 || samples > 4
        || bitsAllocated < 1 || bitsAllocated > 64)
        return 0;
    const qint64 pixels = qint64(rows) * columns;
    if (bitsAllocated == 1)
        return (pixels + 7) / 8;
    // Two pixels share their colour: four bytes for the two, row by row.
    if (photometric.endsWith("_422"))
        return rows * ((qint64(columns) + 1) / 2 * 4);
    return pixels * samples * std::max(1, bitsAllocated / 8);
}

ImageFormat ImageFormat::from(const DicomFile &file, int frame) {
    ImageFormat f;
    f.rows = file.integer(Tag::Rows);
    f.columns = file.integer(Tag::Columns);
    f.samples = std::max(1, file.integer(Tag::SamplesPerPixel, 1));
    // What a file says of its bits goes into sums before it's checked, and
    // may be any number at all. Held to a range no pixel leaves, a wrong one
    // stays wrong and the sums stay sums.
    const auto bits = [](int said) { return std::clamp(said, -1, 1 << 16); };
    f.bitsAllocated = bits(file.integer(Tag::BitsAllocated, 16));
    f.bitsStored = bits(file.integer(Tag::BitsStored, f.bitsAllocated));
    f.highBit = bits(file.integer(Tag::HighBit, f.bitsStored - 1));
    f.isSigned = file.integer(Tag::PixelRepresentation) == 1;
    f.planar = file.integer(Tag::PlanarConfiguration);
    f.photometric = file.first(Tag::Photometric).toUpper();
    if (f.photometric.isEmpty())
        f.photometric = f.samples > 1 ? "RGB" : "MONOCHROME2";
    const DicomElement *slopeElement = file.find(Tag::RescaleSlope, frame);
    const auto slope = file.numbers(slopeElement);
    const auto intercept = file.numbers(file.find(Tag::RescaleIntercept, frame));
    // An explicit 0 is a flat image at the intercept. Only a missing slope is 1.
    f.slope = slope.isEmpty() ? 1 : slope.first();
    f.intercept = intercept.isEmpty() ? 0 : intercept.first();
    // No rescale, but a real-world mapping: enhanced PET often puts the
    // units there instead of Rescale Slope.
    if (!slopeElement) {
        if (const DicomElement *rw = file.find(0x00409096, frame); rw && !rw->items.isEmpty()) {
            double rwSlope = 1, rwIntercept = 0;
            bool have = false;
            for (const auto &e : rw->items.first()) {
                if (e.tag == 0x00409225 && !file.numbers(&e).isEmpty()) {
                    rwSlope = file.numbers(&e).first();
                    have = true;
                } else if (e.tag == 0x00409224 && !file.numbers(&e).isEmpty()) {
                    rwIntercept = file.numbers(&e).first();
                }
            }
            if (have && std::isfinite(rwSlope) && std::isfinite(rwIntercept)) {
                f.slope = rwSlope;
                f.intercept = rwIntercept;
            }
        }
    }
    // A rescale is a file's word too, and may be "nan", or so steep that
    // stored values come out past what a number holds: every one of them, 32
    // bits wide at most and summed over a slab, has to stay a number, or
    // the values are shown as stored.
    if (!std::isfinite((std::abs(f.slope) * 4294967296.0 + std::abs(f.intercept)) * 65536.0)) {
        f.slope = 1;
        f.intercept = 0;
    }
    f.transferSyntax = file.transferSyntax();
    f.littleEndian = file.littleEndian();

    // Number of Frames is the file's word, and everything that goes frame
    // by frame (a slice of the series for each) runs as long as it says; so
    // it's taken only as far as the pixel data could hold: whole frames of
    // uncompressed data, a byte a frame of a video's stream, and an item's
    // 8-byte header for each frame of anything else compressed.
    qint64 room = 0;
    if (file.encapsulated())
        room = isVideo(f.transferSyntax) ? file.pixelLength() : file.pixelLength() / 8;
    else if (const qint64 bytes = f.frameBytes(); bytes > 0)
        room = f.bitsAllocated == 1 ? file.pixelLength() * 8 / (qint64(f.rows) * f.columns) : file.pixelLength() / bytes;
    f.frames = int(std::clamp<qint64>(file.integer(Tag::NumberOfFrames, 1), 1, std::max<qint64>(1, room)));
    return f;
}

int Frame::stored(int x, int y) const {
    const quint16 v = mono.value(qint64(y) * width + x);
    return isSigned ? int(qint16(v)) : int(v);
}

double Frame::value(int x, int y) const { return stored(x, y) * slope + intercept; }

void Frame::range(double &low, double &high) const {
    if (mono.isEmpty()) {
        low = 0;
        high = 255;
        return;
    }
    int lo = INT_MAX, hi = INT_MIN;
    for (quint16 raw : mono) {
        const int v = isSigned ? int(qint16(raw)) : int(raw);
        if (hasPadding && v == padding)
            continue;
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    }
    if (lo > hi)
        lo = hi = 0;
    const double a = lo * slope + intercept, b = hi * slope + intercept;
    low = std::min(a, b);
    high = std::max(a, b);
}

void defaultWindow(const DicomFile &file, const Frame &frame, int frameIndex, double &center, double &width) {
    const auto centers = file.numbers(file.find(Tag::WindowCenter, frameIndex));
    const auto widths = file.numbers(file.find(Tag::WindowWidth, frameIndex));
    // (A window the file spells "nan" or "inf" is no window.)
    if (!centers.isEmpty() && !widths.isEmpty() && widths.first() >= 1 && std::isfinite(centers.first())
        && std::isfinite(widths.first())) {
        center = centers.first();
        width = widths.first();
        return;
    }
    // Without a window, a VOI LUT's input range stands in for one: the
    // values it was made to show. (Its curve itself isn't applied, so the
    // window can still be dragged from there.)
    if (const DicomElement *voi = file.find(Tag::VoiLutSequence, frameIndex); voi && !voi->items.isEmpty()) {
        for (const auto &e : voi->items.first())
            if (e.tag == Tag::LutDescriptor) {
                const auto descriptor = file.numbers(&e);
                if (descriptor.size() >= 2) {
                    // Both are 16-bit values in the standard, the first one
                    // signed when the pixels are.
                    const double entries = descriptor[0] == 0 ? 65536 : std::clamp(toInt(descriptor[0]), 1, 65536);
                    const quint16 mapped = quint16(std::clamp(toInt(descriptor[1]), -32768, 65535));
                    const double first = frame.isSigned ? double(qint16(mapped)) : double(mapped);
                    const double a = first * frame.slope + frame.intercept;
                    const double b = (first + entries - 1) * frame.slope + frame.intercept;
                    center = (a + b) / 2;
                    width = std::max(1.0, std::abs(b - a) + 1);
                    return;
                }
            }
    }
    double low = 0, high = 255;
    frame.range(low, high);
    center = (low + high) / 2;
    width = std::max(1.0, high - low + 1);
}

QImage render(const Frame &frame, double center, double width, bool invert) {
    if (frame.isNull())
        return {};
    if (frame.isColor()) {
        QImage image = frame.color;
        if (invert)
            image.invertPixels();
        return image;
    }

    const bool fileWindow = std::abs(center - frame.windowCenter) < 1e-3 && std::abs(width - frame.windowWidth) < 1e-3;
    if (fileWindow && frame.voiLut.size() == 65536) {
        const bool flip = frame.inverted != invert;
        QImage image(frame.width, frame.height, QImage::Format_Grayscale8);
        if (image.isNull())
            return {};
        const quint16 *src = frame.mono.constData();
        for (int y = 0; y < frame.height; ++y) {
            uchar *line = image.scanLine(y);
            const quint16 *row = src + qint64(y) * frame.width;
            for (int x = 0; x < frame.width; ++x) {
                const uchar g = frame.voiLut[row[x]];
                line[x] = flip ? 255 - g : g;
            }
        }
        return image;
    }

    // DICOM's linear window (PS3.3 C.11.2.1.2), one table entry for every
    // possible stored value, so drawing is a lookup a pixel. A centre that
    // isn't a number would make every entry one that isn't either.
    if (std::isnan(center))
        center = 0;
    width = std::isnan(width) ? 1.0 : std::max(1.0, width);
    const bool flip = frame.inverted != invert;
    static thread_local QVector<uchar> lut(65536);
    for (int k = 0; k < 65536; ++k) {
        const int stored = frame.isSigned ? int(qint16(quint16(k))) : k;
        const double v = stored * frame.slope + frame.intercept;
        double y;
        if (v <= center - 0.5 - (width - 1) / 2)
            y = 0;
        else if (v > center - 0.5 + (width - 1) / 2)
            y = 255;
        else
            y = ((v - (center - 0.5)) / (width - 1) + 0.5) * 255;
        const uchar g = uchar(std::clamp(y, 0.0, 255.0) + 0.5);
        lut[k] = flip ? 255 - g : g;
    }
    QImage image(frame.width, frame.height, QImage::Format_Grayscale8);
    if (image.isNull())
        return {};
    const quint16 *src = frame.mono.constData();
    for (int y = 0; y < frame.height; ++y) {
        uchar *line = image.scanLine(y);
        const quint16 *row = src + qint64(y) * frame.width;
        for (int x = 0; x < frame.width; ++x)
            line[x] = lut[row[x]];
    }
    return image;
}

Frame convertNative(const uchar *data, qint64 size, const ImageFormat &f) {
    if (f.rows <= 0 || f.columns <= 0)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This file has no image size"));
    if (f.bitsAllocated != 8 && f.bitsAllocated != 16 && !(f.bitsAllocated == 32 && f.samples == 1))
        return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"), QStringLiteral("%1-bit").arg(f.bitsAllocated));
    // Every layout takes a byte a pixel at least. A header that promises
    // more pixels than there are bytes is turned away here, before any size
    // is worked out from it or any memory set aside for it.
    const qint64 pixels = qint64(f.rows) * f.columns;
    if (pixels > size)
        return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));

    const int bytes = f.bitsAllocated / 8;
    Frame frame;
    frame.width = f.columns;
    frame.height = f.rows;

    if (f.samples == 1 && bytes == 4) {
        // 32-bit values (dose maps, some PET) are kept in 16 bits: shifted
        // to start at zero, and scaled down only when their range needs it,
        // with the rescale adjusted so the values shown stay the same.
        if (size < pixels * 4)
            return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
        QVector<qint64> values(pixels);
        qint64 lo = LLONG_MAX, hi = LLONG_MIN;
        const int bits = std::clamp(f.bitsStored, 1, 32);
        for (qint64 i = 0; i < pixels; ++i) {
            const quint32 w = f.littleEndian ? qFromLittleEndian<quint32>(data + 4 * i) : qFromBigEndian<quint32>(data + 4 * i);
            const quint32 v = bits >= 32 ? w : w & ((1u << bits) - 1);
            qint64 value = v;
            if (f.isSigned && (v & (1u << (bits - 1))))
                value = qint64(v) - (qint64(1) << bits);
            values[i] = value;
            lo = std::min(lo, value);
            hi = std::max(hi, value);
        }
        const double scale = hi - lo > 65535 ? 65535.0 / double(hi - lo) : 1.0;
        frame.mono.resize(pixels);
        for (qint64 i = 0; i < pixels; ++i)
            frame.mono[i] = quint16(std::llround((values[i] - lo) * scale));
        frame.slope = f.slope / scale;
        frame.intercept = f.intercept + f.slope * double(lo);
        frame.inverted = f.photometric == "MONOCHROME1";
        return frame;
    }

    if (f.samples == 1) {
        if (size < pixels * bytes)
            return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
        const int bits = std::clamp(f.bitsStored, 1, f.bitsAllocated);
        const int shift = int(std::clamp<qint64>(qint64(f.highBit) + 1 - bits, 0, 31));
        const quint32 mask = bits >= 32 ? 0xFFFFFFFF : (1u << bits) - 1;
        frame.mono.resize(pixels);
        for (qint64 i = 0; i < pixels; ++i) {
            quint32 w = bytes == 1 ? data[i]
                        : f.littleEndian ? qFromLittleEndian<quint16>(data + 2 * i)
                                         : qFromBigEndian<quint16>(data + 2 * i);
            quint32 v = (w >> shift) & mask;
            if (f.isSigned && (v & (1u << (bits - 1))))
                v |= ~mask;
            frame.mono[i] = quint16(v);
        }
        frame.isSigned = f.isSigned;
        frame.slope = f.slope;
        frame.intercept = f.intercept;
        frame.inverted = f.photometric == "MONOCHROME1";
        return frame;
    }

    if (f.samples != 3)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"), QStringLiteral("%1 samples").arg(f.samples));

    const bool subsampled = f.photometric == "YBR_FULL_422" || f.photometric == "YBR_PARTIAL_422";
    if (subsampled && bytes != 1)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"),
                      QStringLiteral("%1, %2-bit").arg(f.photometric).arg(f.bitsAllocated));
    // Two pixels share their colour, Y1 Y2 Cb Cr, so a row is whole groups
    // of four bytes, the last pixel of an odd one in a group of its own.
    const qint64 rowBytes = subsampled ? (qint64(f.columns) + 1) / 2 * 4 : qint64(f.columns) * 3 * bytes;
    if (size / rowBytes < f.rows)
        return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
    frame.color = QImage(f.columns, f.rows, QImage::Format_RGB888);
    if (frame.color.isNull())
        return tooBig(f.columns, f.rows);
    if (subsampled) {
        for (int y = 0; y < f.rows; ++y) {
            uchar *line = frame.color.scanLine(y);
            for (int x = 0; x < f.columns; x += 2) {
                const uchar *q = data + y * rowBytes + x * 2;
                ybr(f.photometric, q[0], q[2], q[3], line + 3 * x);
                if (x + 1 < f.columns)
                    ybr(f.photometric, q[1], q[2], q[3], line + 3 * (x + 1));
            }
        }
        return frame;
    }
    const bool ybrColour = f.photometric.startsWith("YBR_FULL") || f.photometric.startsWith("YBR_PARTIAL");
    const int down = std::max(0, std::clamp(f.bitsStored, 8, 16) - 8);
    auto sample = [&](qint64 pixel, int s) -> int {
        const qint64 i = f.planar == 1 ? s * pixels + pixel : pixel * 3 + s;
        const int v = bytes == 1 ? data[i]
                      : f.littleEndian ? qFromLittleEndian<quint16>(data + 2 * i) : qFromBigEndian<quint16>(data + 2 * i);
        return bytes == 1 ? v : std::min(255, v >> down);
    };
    for (int y = 0; y < f.rows; ++y) {
        uchar *line = frame.color.scanLine(y);
        for (int x = 0; x < f.columns; ++x) {
            const qint64 p = qint64(y) * f.columns + x;
            if (ybrColour)
                ybr(f.photometric, sample(p, 0), sample(p, 1), sample(p, 2), line + 3 * x);
            else
                for (int s = 0; s < 3; ++s)
                    line[3 * x + s] = uchar(sample(p, s));
        }
    }
    return frame;
}

QByteArray decodeRle(const QByteArray &data, const ImageFormat &f, QString *error) {
    // PS3.5 annex G: a header of up to 15 segment offsets, then one
    // PackBits segment per byte of each sample, most significant first.
    auto fail = [&](const char *reason) {
        if (error)
            *error = reason;
        return QByteArray();
    };
    const qint64 pixels = qint64(f.rows) * f.columns;
    const int bytes = f.bitsAllocated / 8;
    if (data.size() < 64 || bytes < 1 || f.rows <= 0 || f.columns <= 0)
        return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    const quint32 count = qFromLittleEndian<quint32>(p);
    if (count > 15 || count != qint64(f.samples) * bytes)
        return fail(QT_TRANSLATE_NOOP("dicolens", "This RLE image is damaged"));
    // The longest run is 128 bytes out of two, so a segment grows 64 times
    // at most: a picture bigger than that many times the data is promised
    // by the header alone, and no memory is set aside for it.
    if (pixels / 64 > data.size())
        return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
    // Rebuilt as planar, little-endian samples for convertNative.
    QByteArray out(pixels * count, 0);
    auto *o = reinterpret_cast<uchar *>(out.data());
    for (quint32 segment = 0; segment < count; ++segment) {
        const qint64 start = qFromLittleEndian<quint32>(p + 4 + 4 * segment);
        const qint64 end = segment + 1 < count ? qFromLittleEndian<quint32>(p + 8 + 4 * segment) : data.size();
        const int sample = segment / bytes;
        const int byte = bytes - 1 - segment % bytes;
        qint64 i = start, n = 0;
        auto put = [&](uchar v) {
            if (n < pixels)
                o[(sample * pixels + n) * bytes + byte] = v;
            ++n;
        };
        const qint64 stop = std::min<qint64>(end, data.size());
        while (i < stop && n < pixels) {
            const int header = qint8(p[i++]);
            if (header >= 0) {
                if (i + header >= stop)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
                for (int k = 0; k <= header; ++k)
                    put(p[i++]);
            } else if (header != -128) {
                if (i >= stop)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
                const uchar v = p[i++];
                for (int k = 0; k < 1 - header; ++k)
                    put(v);
            }
        }
        // A segment that ends before its plane is full is a picture cut
        // short, not one with a black remainder.
        if (n < pixels)
            return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
    }
    return out;
}

bool isVideo(const QString &uid) {
    return uid.startsWith("1.2.840.10008.1.2.4.10");
}

bool canDecode(const QString &uid) {
    return uid == "1.2.840.10008.1.2" || uid == "1.2.840.10008.1.2.1" || uid == "1.2.840.10008.1.2.2" ||
           isRle(uid) || !demuxerFor(uid).isEmpty() || isVideo(uid);
}

Frame decodeFrame(const DicomFile &file, int frameIndex, const QList<QByteArray> *split) {
    if (!file.hasPixelData())
        return failed(QT_TRANSLATE_NOOP("dicolens", "This file has no image"));
    ImageFormat f = ImageFormat::from(file, frameIndex);
    if (f.rows <= 0 || f.columns <= 0)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This file has no image size"));
    if (frameIndex < 0 || frameIndex >= f.frames)
        return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
    const QString uid = f.transferSyntax;
    const bool palette = f.photometric == "PALETTE COLOR";

    // Uncompressed frames lie one after another, each as long as the header's
    // sizes make it; sizes past the standard's own make none.
    const qint64 frameBytes = f.frameBytes();
    if (!file.encapsulated() && frameBytes == 0)
        return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"),
                      QStringLiteral("%1 × %2, %3 × %4-bit").arg(f.columns).arg(f.rows).arg(f.samples).arg(f.bitsAllocated));

    Frame frame;
    if (!file.encapsulated() && f.bitsAllocated == 1 && f.samples == 1) {
        // Bits are packed across frames, least significant first; spread
        // to a byte a pixel and read as 8-bit.
        const qint64 pixels = qint64(f.rows) * f.columns;
        const qint64 firstBit = qint64(frameIndex) * pixels;
        const QByteArray packed = file.readPixels(firstBit / 8, (firstBit % 8 + pixels + 7) / 8);
        if (packed.size() * 8 < firstBit % 8 + pixels)
            return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
        QByteArray bytes(pixels, 0);
        for (qint64 i = 0; i < pixels; ++i) {
            const qint64 bit = firstBit % 8 + i;
            bytes[i] = char((uchar(packed[bit / 8]) >> (bit % 8)) & 1);
        }
        ImageFormat spread = f;
        spread.bitsAllocated = spread.bitsStored = 8;
        spread.highBit = 7;
        spread.isSigned = false;
        frame = convertNative(reinterpret_cast<const uchar *>(bytes.constData()), bytes.size(), spread);
    } else if (!file.encapsulated()) {
        // (The frame is one the data has room for, unless there's room for
        // none, so its place is in the data or just past it.)
        const qint64 offset = qint64(frameIndex) * frameBytes;
        if (offset + frameBytes > file.pixelLength())
            return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
        QByteArray data;
        if (!f.littleEndian && f.bitsAllocated == 8 && file.pixelVr() == "OW") {
            // 8-bit pixels written as 16-bit words: a big-endian file swaps
            // each word's bytes like any other word's, so the pixels lie in
            // pairs the wrong way round, whichever byte a frame starts on.
            const qint64 from = offset - offset % 2;
            QByteArray words = file.readPixels(from, offset + frameBytes + 1 - from);
            for (qsizetype i = 0; i + 1 < words.size(); i += 2)
                std::swap(words[i], words[i + 1]);
            data = words.mid(offset - from, frameBytes);
        } else {
            data = file.readPixels(offset, frameBytes);
        }
        // Big-endian files store 8-bit pixels as bytes, which need no swap.
        ImageFormat native = f;
        if (file.pixelVr() == "OB")
            native.littleEndian = true;
        frame = convertNative(reinterpret_cast<const uchar *>(data.constData()), data.size(), native);
    } else {
        const QList<QByteArray> frames = split ? *split
            : DicomFile::splitFrames(file.readPixels(0, file.pixelLength()), f.frames);
        if (frameIndex >= frames.size() || frames[frameIndex].isEmpty())
            return failed(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
        const QByteArray &codestream = frames[frameIndex];
        if (isRle(uid)) {
            QString error;
            const QByteArray planes = decodeRle(codestream, f, &error);
            if (planes.isEmpty())
                return failed(error);
            ImageFormat planar = f;
            planar.planar = 1;
            planar.littleEndian = true;
            // RLE keeps the photometric the header names. YBR_FULL is Y, Cb, Cr
            // by plane; rewriting it as RGB paints chroma as red and blue.
            // 4:2:2 is not an RLE photometric.
            if (planar.photometric.contains("422"))
                return failed(QT_TRANSLATE_NOOP("dicolens", "This image's pixel format isn't supported"), planar.photometric);
            frame = convertNative(reinterpret_cast<const uchar *>(planes.constData()), planes.size(), planar);
        } else if (uid == "1.2.840.10008.1.2.4.57" || uid == "1.2.840.10008.1.2.4.70") {
            frame = decodeLossless(codestream, f);
        } else if (const QString demuxer = demuxerFor(uid); !demuxer.isEmpty()) {
            frame = runFfmpeg(codestream, demuxer, f);
        } else {
            QString name = Dictionary::transferSyntaxName(uid);
            return failed(QT_TRANSLATE_NOOP("dicolens", "This image is compressed in a way Dicolens can't read"), name.isEmpty() ? uid : name);
        }
    }
    if (frame.error.isEmpty() && palette)
        frame = applyPalette(frame, file);
    if (!frame.error.isEmpty())
        return frame;
    if (!frame.isColor()) {
        // A modality LUT stands in for a missing rescale. Its output is the
        // value, stored as itself.
        if (!file.find(Tag::RescaleSlope, frameIndex)) {
            if (const DicomElement *seq = file.find(0x00283000, frameIndex); seq && !seq->items.isEmpty() && !frame.mono.isEmpty()) {
                const DicomElement *descriptor = nullptr, *data = nullptr;
                for (const auto &e : seq->items.first()) {
                    if (e.tag == Tag::LutDescriptor)
                        descriptor = &e;
                    else if (e.tag == 0x00283006)
                        data = &e;
                }
                const auto described = file.numbers(descriptor);
                if (descriptor && data && described.size() >= 2 && !data->value.isEmpty()) {
                    const int entries = described[0] == 0 ? 65536 : std::clamp(toInt(described[0]), 1, 65536);
                    const int first = toInt(described[1]);
                    auto mapped = [&](int index) {
                        index = std::clamp(index, 0, entries - 1);
                        if (data->value.size() >= (index + 1) * 2)
                            return int(file.littleEndian() ? qFromLittleEndian<quint16>(data->value.constData() + index * 2)
                                                           : qFromBigEndian<quint16>(data->value.constData() + index * 2));
                        return int(uchar(data->value[std::min(index, int(data->value.size()) - 1)]));
                    };
                    for (quint16 &raw : frame.mono) {
                        const int stored = frame.isSigned ? int(qint16(raw)) : int(raw);
                        raw = quint16(mapped(stored - first));
                    }
                    frame.isSigned = false;
                    frame.slope = 1;
                    frame.intercept = 0;
                }
            }
        }
        if (const DicomElement *voi = file.find(Tag::VoiLutSequence, frameIndex); voi && !voi->items.isEmpty()) {
            const DicomElement *descriptor = nullptr, *data = nullptr;
            for (const auto &e : voi->items.first()) {
                if (e.tag == Tag::LutDescriptor)
                    descriptor = &e;
                else if (e.tag == 0x00283006)
                    data = &e;
            }
            const auto described = file.numbers(descriptor);
            if (descriptor && data && described.size() >= 3 && !data->value.isEmpty()) {
                const int entries = described[0] == 0 ? 65536 : std::clamp(toInt(described[0]), 1, 65536);
                const int first = toInt(described[1]);
                const int bits = std::clamp(toInt(described[2]), 1, 16);
                const int down = std::max(0, bits - 8);
                QVector<quint8> table(65536);
                for (int k = 0; k < 65536; ++k) {
                    const int stored = frame.isSigned ? int(qint16(quint16(k))) : k;
                    const int index = std::clamp(int(std::lround(stored * frame.slope + frame.intercept)) - first, 0, entries - 1);
                    int raw = 0;
                    if (bits <= 8 && index < data->value.size())
                        raw = uchar(data->value[index]);
                    else if (data->value.size() >= (index + 1) * 2)
                        raw = int(file.littleEndian() ? qFromLittleEndian<quint16>(data->value.constData() + index * 2)
                                                      : qFromBigEndian<quint16>(data->value.constData() + index * 2))
                              >> down;
                    table[k] = uchar(std::clamp(raw, 0, 255));
                }
                frame.voiLut = table;
            }
        }
        // A presentation LUT can say the image is meant to be seen inverted.
        if (file.first(Tag::PresentationLutShape).toUpper() == "INVERSE")
            frame.inverted = !frame.inverted;
        // Padding marks the area outside the scanned field; it isn't part
        // of the image's range.
        if (file.has(Tag::PixelPaddingValue)) {
            const int padding = file.integer(Tag::PixelPaddingValue);
            frame.hasPadding = true;
            frame.padding = f.isSigned ? int(qint16(quint16(padding))) : padding;
        }
    }
    defaultWindow(file, frame, frameIndex, frame.windowCenter, frame.windowWidth);
    return frame;
}

QList<QByteArray> readFrames(const DicomFile &file) {
    if (!file.encapsulated())
        return {};
    return DicomFile::splitFrames(file.readPixels(0, file.pixelLength()),
                                  std::max(1, file.integer(Tag::NumberOfFrames, 1)));
}

QList<Frame> decodeVideo(const DicomFile &file, int maxFrames) {
    const ImageFormat f = ImageFormat::from(file);
    const QByteArray span = file.readPixels(0, file.pixelLength());
    QByteArray stream;
    for (const auto &fragment : DicomFile::splitFrames(span, 1))
        stream += fragment;
    if (ffmpeg().isEmpty())
        return {failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg isn't installed, and this image needs it"))};

    QProcess process;
    QStringList arguments{"-v", "error", "-i", "-"};
    if (maxFrames > 0)
        arguments << "-frames:v" << QString::number(maxFrames);
    process.start(ffmpeg(), arguments + QStringList{"-f", "rawvideo", "-pix_fmt", "rgb24", "-"});
    if (!process.waitForStarted(10000))
        return {failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg couldn't be started"), process.errorString())};
    process.write(stream);
    process.closeWriteChannel();
    if (!process.waitForFinished(300000)) {
        process.kill();
        process.waitForFinished(1000);
        return {failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg took too long to decode this image"))};
    }
    const QByteArray output = process.readAllStandardOutput();
    // (Sizes past the standard's 16 bits aren't multiplied out.)
    const qint64 frameBytes = f.rows > 0 && f.columns > 0 && f.rows <= 65535 && f.columns <= 65535 ? qint64(f.rows) * f.columns * 3 : 0;
    if (process.exitCode() != 0 || frameBytes <= 0 || output.size() < frameBytes)
        return {failed(QT_TRANSLATE_NOOP("dicolens", "ffmpeg couldn't decode this image"), QString::fromUtf8(process.readAllStandardError()).trimmed())};

    QList<Frame> frames;
    for (qint64 offset = 0; offset + frameBytes <= output.size(); offset += frameBytes) {
        Frame frame;
        frame.width = f.columns;
        frame.height = f.rows;
        frame.color = QImage(f.columns, f.rows, QImage::Format_RGB888);
        for (int y = 0; y < f.rows; ++y)
            std::memcpy(frame.color.scanLine(y), output.constData() + offset + qint64(y) * f.columns * 3, f.columns * 3);
        frames << frame;
    }
    return frames;
}

// Colour scales for grey values: hot iron, rainbow, and the usual PET one.
QRgb colorScale(int map, int g) {
    const double t = g / 255.0;
    auto mix = [](const QList<QPair<double, QColor>> &stops, double t) {
        for (int i = 1; i < stops.size(); ++i)
            if (t <= stops[i].first) {
                const double f = (t - stops[i - 1].first) / (stops[i].first - stops[i - 1].first);
                const QColor &a = stops[i - 1].second, &b = stops[i].second;
                return qRgb(qRound(a.red() + (b.red() - a.red()) * f), qRound(a.green() + (b.green() - a.green()) * f),
                            qRound(a.blue() + (b.blue() - a.blue()) * f));
            }
        return stops.last().second.rgb();
    };
    static const QList<QPair<double, QColor>> hot{{0, Qt::black}, {0.4, QColor(200, 0, 0)}, {0.75, QColor(255, 200, 0)}, {1, Qt::white}};
    static const QList<QPair<double, QColor>> rainbow{
        {0, QColor(0, 0, 80)}, {0.2, QColor(0, 0, 255)}, {0.4, QColor(0, 255, 255)}, {0.6, QColor(0, 255, 0)},
        {0.8, QColor(255, 255, 0)}, {1, QColor(255, 0, 0)}};
    static const QList<QPair<double, QColor>> pet{
        {0, Qt::black}, {0.2, QColor(0, 0, 160)}, {0.4, QColor(120, 0, 180)}, {0.6, QColor(230, 0, 60)},
        {0.8, QColor(255, 170, 0)}, {1, Qt::white}};
    return mix(map == 1 ? hot : map == 2 ? pet : rainbow, t);
}
