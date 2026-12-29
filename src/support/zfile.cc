/*

MIT License

Copyright (c) 2022 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

#include "support/zfile.h"

#include <limits>

ssize_t PCSX::ZReader::rSeek(ssize_t pos, int wheel) {
    ssize_t base;
    switch (wheel) {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_END:
            if (m_size < 0) {
                throw std::runtime_error("Unable to seek from end without knowing full size");
            }
            base = m_size;
            break;
        case SEEK_CUR:
            base = m_filePtr;
            break;
        default:
            return m_filePtr;
    }
    // base is never negative, so neither sum can overflow.
    ssize_t target;
    if (pos < 0) {
        target = pos < -base ? 0 : base + pos;
    } else {
        target = pos > std::numeric_limits<ssize_t>::max() - base ? std::numeric_limits<ssize_t>::max() : base + pos;
    }
    if ((m_size >= 0) && (target > m_size)) target = m_size;
    m_filePtr = target;
    return m_filePtr;
}

ssize_t PCSX::ZReader::read(void *dest_, size_t size) {
    uint8_t *dest = reinterpret_cast<uint8_t *>(dest_);

    ssize_t dumpDelta = m_filePtr - m_zstream.total_out;
    if (dumpDelta < 0) {
        dumpDelta = m_filePtr;
        m_filePtr = 0;
        m_hitEOF = false;
        inflateEnd(&m_zstream);
        // Restart from the first byte of the compressed stream, with the same window bits.
        m_zstream.avail_in = 0;
        m_zstream.next_in = m_inBuffer;
        if (inflateInit2(&m_zstream, windowBits()) != Z_OK) return -1;
    } else if (!m_hitEOF) {
        // decompSome advances m_filePtr from where inflate is, and the dump below walks it to the target.
        m_filePtr = m_zstream.total_out;
    }
    if (m_hitEOF) return -1;
    // An empty block gives nothing and still moves on. No progress at all is the end of the data.
    bool stuck = false;
    auto decompSome = [this, &stuck](void *dest, ssize_t size) -> ssize_t {
        const auto before = m_zstream.total_in;
        m_zstream.avail_out = size;
        m_zstream.next_out = reinterpret_cast<decltype(m_zstream.next_out)>(dest);
        if (!m_zstream.avail_in) {
            ssize_t block = m_file->readAt(m_inBuffer, sizeof(m_inBuffer), m_zstream.total_in);
            if (block < 0) return block;
            m_zstream.avail_in = block;
            m_zstream.next_in = m_inBuffer;
        }
        auto res = inflate(&m_zstream, Z_FINISH);
        if ((res < 0) && (res != Z_BUF_ERROR)) {
            return -1;
        }
        ssize_t delta = size - m_zstream.avail_out;
        m_filePtr += delta;
        if (res == Z_STREAM_END) m_hitEOF = true;
        stuck = !delta && (m_zstream.total_in == before);
        return delta;
    };
    ssize_t ret = 0;
    while (dumpDelta) {
        uint8_t dummy[256];
        ssize_t toDump = std::min(ssize_t(sizeof(dummy)), dumpDelta);
        ssize_t p = decompSome(dummy, toDump);
        if (p < 0) return p;
        dumpDelta -= p;
        if (m_hitEOF || stuck) break;
    }
    while (size) {
        if (m_hitEOF) break;
        ssize_t p = decompSome(dest, size);
        if (p < 0) return p;
        if (stuck) break;
        size -= p;
        ret += p;
        dest += p;
    }

    return ret;
}

ssize_t PCSX::ZCache::read(void *dest_, size_t size) {
    uint8_t *dest = reinterpret_cast<uint8_t *>(dest_);
    const size_t end = m_ptr + std::min(size, m_size - m_ptr);
    // Nothing comes after a short block: it's the last one, or the data ends too early.
    while ((m_cached < end) && (m_cached % c_blockSize == 0)) {
        auto block = std::make_unique<uint8_t[]>(c_blockSize);
        const ssize_t got = m_file->read(block.get(), std::min(c_blockSize, m_size - m_cached));
        if (got <= 0) break;
        m_blocks.push_back(std::move(block));
        m_cached += got;
    }
    ssize_t ret = 0;
    while (m_ptr < std::min(end, m_cached)) {
        const size_t offset = m_ptr % c_blockSize;
        const size_t count = std::min(std::min(end, m_cached) - m_ptr, c_blockSize - offset);
        memcpy(dest + ret, m_blocks[m_ptr / c_blockSize].get() + offset, count);
        m_ptr += count;
        ret += count;
    }
    return ret;
}

ssize_t PCSX::ZWriter::write(const void *dest, size_t size) {
    m_zstream.avail_in = size;
    m_zstream.next_in = static_cast<Bytef *>(const_cast<void *>(dest));

    while (m_zstream.avail_in) {
        void *data = malloc(c_chunkSize);
        m_zstream.avail_out = c_chunkSize;
        m_zstream.next_out = static_cast<Bytef *>(data);
        deflate(&m_zstream, Z_NO_FLUSH);
        Slice out;
        out.acquire(data, c_chunkSize - m_zstream.avail_out);
        m_file->write(std::move(out));
    }

    return size;
}

void PCSX::ZWriter::closeInternal() {
    int r = Z_OK;
    while (r != Z_STREAM_END) {
        void *data = malloc(c_chunkSize);
        m_zstream.avail_out = c_chunkSize;
        m_zstream.next_out = static_cast<Bytef *>(data);
        r = deflate(&m_zstream, Z_FINISH);
        Slice out;
        out.acquire(data, c_chunkSize - m_zstream.avail_out);
        m_file->write(std::move(out));
    }
    deflateEnd(&m_zstream);
}
