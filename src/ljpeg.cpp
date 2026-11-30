#include "ljpeg.h"

#include <QCoreApplication>

#include <array>

namespace {

struct Huffman {
    // Canonical codes by length (T.81 annex C), and the values they stand for.
    std::array<int, 17> minCode{}, maxCode{}, valueIndex{};
    QVector<uchar> values;
    bool defined = false;

    void build(const uchar *counts, const uchar *symbols, int total) {
        values = QVector<uchar>(symbols, symbols + total);
        int code = 0, k = 0;
        for (int length = 1; length <= 16; ++length) {
            valueIndex[length] = k;
            minCode[length] = code;
            code += counts[length - 1];
            k += counts[length - 1];
            maxCode[length] = counts[length - 1] ? code - 1 : -1;
            code <<= 1;
        }
        defined = true;
    }
};

class Bits {
public:
    Bits(const uchar *data, int size, int pos) : m_data(data), m_size(size), m_pos(pos) {}

    int bit() {
        if (m_count == 0)
            fill();
        --m_count;
        return (m_buffer >> m_count) & 1;
    }

    int bits(int n) {
        int v = 0;
        for (int i = 0; i < n; ++i)
            v = (v << 1) | bit();
        return v;
    }

    // Skips to the next restart marker, dropping the partial byte.
    void restart() {
        m_count = 0;
        m_marker = false;
        while (m_pos + 1 < m_size) {
            if (m_data[m_pos] == 0xFF && m_data[m_pos + 1] >= 0xD0 && m_data[m_pos + 1] <= 0xD7) {
                m_pos += 2;
                return;
            }
            ++m_pos;
        }
        // No marker: what's left is no data either.
        m_pos = m_size;
    }

    // Whether a bit was asked for that the data didn't have: past its end,
    // or past the marker that ends this stretch of it. An encoder pads the
    // last byte before a marker with ones, so a whole stream never comes to
    // this; one cut short does, and what was read since is made up.
    bool ranOut() const { return m_ranOut; }

private:
    void fill() {
        // A marker ends the entropy-coded data; past it, read zeros.
        uchar byte = 0;
        if (!m_marker && m_pos < m_size) {
            byte = m_data[m_pos];
            if (byte == 0xFF) {
                const uchar next = m_pos + 1 < m_size ? m_data[m_pos + 1] : 0;
                if (next == 0x00) {
                    m_pos += 2;
                } else {
                    m_marker = true;
                    m_ranOut = true;
                    byte = 0;
                }
            } else {
                ++m_pos;
            }
        } else {
            m_ranOut = true;
        }
        m_buffer = byte;
        m_count = 8;
    }

    const uchar *m_data;
    int m_size;
    int m_pos;
    int m_buffer = 0;
    int m_count = 0;
    bool m_marker = false;
    bool m_ranOut = false;
};

int decodeSymbol(Bits &bits, const Huffman &table) {
    int code = 0;
    for (int length = 1; length <= 16; ++length) {
        code = (code << 1) | bits.bit();
        if (table.maxCode[length] >= 0 && code <= table.maxCode[length] && code >= table.minCode[length])
            return table.values.value(table.valueIndex[length] + code - table.minCode[length]);
    }
    return -1;
}

int u16(const uchar *p) { return p[0] << 8 | p[1]; }

}

bool decodeLosslessJpeg(const QByteArray &stream, LosslessJpeg &out, QString *error, bool *notLossless) {
    auto fail = [&](const char *reason) {
        if (error)
            *error = reason;
        return false;
    };
    const auto *data = reinterpret_cast<const uchar *>(stream.constData());
    const int size = stream.size();
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8)
        return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));

    Huffman tables[4];
    int restartInterval = 0;
    int componentIds[4] = {0, 0, 0, 0};
    bool frameSeen = false;
    int pos = 2;

    while (pos + 4 <= size) {
        if (data[pos] != 0xFF) {
            ++pos;
            continue;
        }
        const uchar marker = data[pos + 1];
        if (marker == 0xFF) {
            ++pos;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            pos += 2;
            continue;
        }
        if (marker == 0xD9)
            break;
        const int length = u16(data + pos + 2);
        const uchar *segment = data + pos + 4;
        const int segmentSize = length - 2;
        if (length < 2 || pos + 2 + length > size)
            return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));

        if (marker == 0xC4) {
            int i = 0;
            while (i + 17 <= segmentSize) {
                const int id = segment[i] & 0x0F;
                int total = 0;
                for (int k = 0; k < 16; ++k)
                    total += segment[i + 1 + k];
                if (id > 3 || i + 17 + total > segmentSize)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
                tables[id].build(segment + i + 1, segment + i + 17, total);
                i += 17 + total;
            }
        } else if (marker == 0xDD) {
            if (segmentSize < 2)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            restartInterval = u16(segment);
        } else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            if (marker != 0xC3) {
                if (notLossless)
                    *notLossless = true;
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image isn't lossless"));
            }
            if (segmentSize < 6)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            out.precision = segment[0];
            out.height = u16(segment + 1);
            out.width = u16(segment + 3);
            out.components = segment[5];
            if (out.components < 1 || out.components > 4 || out.precision < 2 || out.precision > 16 ||
                out.width <= 0 || out.height <= 0 || segmentSize < 6 + 3 * out.components)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            for (int c = 0; c < out.components; ++c) {
                componentIds[c] = segment[6 + 3 * c];
                // Lossless images in DICOM aren't subsampled.
                if (segment[7 + 3 * c] != 0x11)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image's layout isn't supported"));
            }
            frameSeen = true;
        } else if (marker == 0xDA) {
            if (!frameSeen)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            if (segmentSize < 1)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            const int count = segment[0];
            if (count != out.components)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image's layout isn't supported"));
            if (segmentSize < 4 + 2 * count)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            int tableFor[4];
            for (int s = 0; s < count; ++s) {
                const int id = segment[1 + 2 * s];
                int c = 0;
                while (c < out.components && componentIds[c] != id)
                    ++c;
                if (c != s)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image's layout isn't supported"));
                tableFor[s] = segment[2 + 2 * s] >> 4;
                if (tableFor[s] > 3 || !tables[tableFor[s]].defined)
                    return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
            }
            const int predictor = segment[1 + 2 * count];
            const int pointTransform = segment[3 + 2 * count] & 0x0F;
            if (predictor < 1 || predictor > 7 || pointTransform >= out.precision)
                return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));

            const int width = out.width, height = out.height, n = out.components;
            // Every sample takes a bit of the data at least, so a header that
            // promises more than the data could hold isn't believed: it would
            // have the size of the picture's memory, and the time to fill it.
            if (qint64(width) * height * n > qint64(size - (pos + 2 + length)) * 8)
                return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
            const int bits = out.precision - pointTransform;
            const int mask = (1 << out.precision) - 1;
            out.samples = QVector<quint16>(qint64(width) * height * n);
            quint16 *pixels = out.samples.data();
            Bits reader(data, size, pos + 2 + length);
            int untilRestart = restartInterval;
            // Samples decoded before this index belong to an earlier restart
            // interval, and are not neighbours of this one. At the start,
            // none have been decoded.
            qint64 restartAt = 0;

            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    if (restartInterval && untilRestart == 0) {
                        reader.restart();
                        untilRestart = restartInterval;
                        restartAt = (qint64(y) * width + x) * n;
                    }
                    for (int c = 0; c < n; ++c) {
                        const int symbol = decodeSymbol(reader, tables[tableFor[c]]);
                        // (A code made of the zeros read past the end is no
                        // fault of the stream's: it was cut short.)
                        if (symbol < 0 || symbol > 16)
                            return fail(reader.ranOut() ? QT_TRANSLATE_NOOP("dicolens", "The image data is cut short")
                                                        : QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
                        int diff = 0;
                        if (symbol == 16) {
                            diff = 32768;
                        } else if (symbol > 0) {
                            diff = reader.bits(symbol);
                            if (diff < (1 << (symbol - 1)))
                                diff -= (1 << symbol) - 1;
                        }
                        const qint64 i = (qint64(y) * width + x) * n + c;
                        // Neighbours are kept unshifted while predicting.
                        // One from before the last restart isn't a neighbour.
                        auto at = [&](qint64 k) { return int(pixels[k]) >> pointTransform; };
                        const int fallback = 1 << (bits - 1);
                        const bool left = x > 0 && i - n >= restartAt;
                        const bool up = y > 0 && i - qint64(width) * n >= restartAt;
                        const bool upLeft = x > 0 && y > 0 && i - qint64(width) * n - n >= restartAt;
                        const int a = left ? at(i - n) : fallback;
                        const int b = up ? at(i - qint64(width) * n) : fallback;
                        const int cc = upLeft ? at(i - qint64(width) * n - n) : fallback;
                        int prediction;
                        if (!left && !up)
                            prediction = fallback;
                        else if (!up)
                            prediction = a;
                        else if (!left)
                            prediction = b;
                        else {
                            switch (predictor) {
                            case 1: prediction = a; break;
                            case 2: prediction = b; break;
                            case 3: prediction = cc; break;
                            case 4: prediction = a + b - cc; break;
                            case 5: prediction = a + ((b - cc) >> 1); break;
                            case 6: prediction = b + ((a - cc) >> 1); break;
                            default: prediction = (a + b) >> 1; break;
                            }
                        }
                        const int value = (prediction + diff) & ((1 << bits) - 1);
                        pixels[i] = quint16((value << pointTransform) & mask);
                    }
                    if (restartInterval)
                        --untilRestart;
                }
                // Zeros read past the end decode to something, a smear of
                // the last line's values; a picture cut short isn't one to
                // show as if it were whole.
                if (reader.ranOut())
                    return fail(QT_TRANSLATE_NOOP("dicolens", "The image data is cut short"));
            }
            return true;
        }
        pos += 2 + length;
    }
    return fail(QT_TRANSLATE_NOOP("dicolens", "This JPEG image is damaged"));
}
