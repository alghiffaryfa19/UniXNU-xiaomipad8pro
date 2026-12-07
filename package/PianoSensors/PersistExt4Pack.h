/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PERSIST_EXT4_PACK_H
#define PERSIST_EXT4_PACK_H

#include "PersistExt4Ro.h"
#include "SensorsLoad.h"

namespace persist_ext4 {

constexpr char ImageRegistry[] = "/sensors/registry";
constexpr char PackRegistry[] = "/mnt/vendor/persist/sensors/registry";
constexpr char PackRegistryVersion[] = "/mnt/vendor/persist/sensors/registry/sns_reg_version";

inline bool registryPath(const char *path)
{
    size_t i = 0;
    while (PackRegistry[i] && path[i] == PackRegistry[i]) ++i;
    return !PackRegistry[i] && (!path[i] || path[i] == '/');
}

inline bool openPack(const uint8_t *bytes, uint32_t size, SspPack &pack)
{
    SspHeader header;
    return size <= SL_MAX_BYTES && !ssp_header(bytes, size, &header) &&
           header.total == size && !ssp_open(&pack, &header, bytes + SSP_HEADER);
}

// Files first, then each of their parent directories. Omit empty directory
// branches, as the pack producer does. The visitor receives a null inode for dirs.
template <typename Visit>
Result walkRegistry(Reader &image, Visit visit)
{
    struct Frame {
        Inode dir;
        uint64_t cursor;
        size_t length;
        bool hasFiles;
    };
    Frame stack[MaxDepth - 1]; // /sensors/registry already uses two components
    Result rc = image.lookup(ImageRegistry, sizeof ImageRegistry - 1, stack[0].dir);
    if (rc != Result::Ok) return rc;
    if (!stack[0].dir.directory()) return Result::Corrupt;

    char path[SSP_PATH] = "/mnt/vendor/persist/sensors/registry";
    stack[0].cursor = 0;
    stack[0].length = sizeof PackRegistry - 1;
    stack[0].hasFiles = false;
    unsigned depth = 0, visited = 0;
    constexpr uint64_t maxDirectoryBytes = 16u << 20;
    uint64_t directoryBytes = stack[0].dir.size();
    for (;;) {
        Frame &frame = stack[depth];
        DirEntry entry;
        rc = image.next(frame.dir, frame.cursor, entry);
        if (rc == Result::End) {
            if (frame.hasFiles) {
                path[frame.length] = '\0';
                rc = visit(path, frame.length, nullptr);
                if (rc != Result::Ok) return rc;
            }
            if (!depth) return frame.hasFiles ? Result::Ok : Result::NotFound;
            if (frame.hasFiles) stack[depth - 1].hasFiles = true;
            --depth;
            continue;
        }
        if (rc != Result::Ok) return rc;
        if (++visited > SSP_MAX_ENTRIES || depth + 2 == MaxDepth || frame.length + 1 + entry.length >= sizeof path)
            return Result::Limit;

        size_t length = frame.length;
        path[length++] = '/';
        for (size_t i = 0; i < entry.length; ++i) path[length++] = entry.name[i];
        path[length] = '\0';
        Inode child;
        rc = image.inode(entry.inode, child);
        if (rc != Result::Ok) return rc;
        if (child.directory()) {
            if (child.size() > maxDirectoryBytes - directoryBytes) return Result::Limit;
            for (unsigned i = 0; i <= depth; ++i)
                if (stack[i].dir.number() == child.number()) return Result::Corrupt;
            directoryBytes += child.size();
            stack[++depth] = {child, 0, length, false};
        } else {
            rc = visit(path, length, &child);
            if (rc != Result::Ok) return rc;
            frame.hasFiles = true;
        }
    }
}

struct PackLayout {
    uint32_t count = 0, names = 0, data = 0;

    uint32_t bytes() const { return SSP_HEADER + count * SSP_ENTRY + names + data; }

    // nameLength includes no terminator.
    bool add(size_t nameLength, uint64_t size)
    {
        if (count == SSP_MAX_ENTRIES || nameLength >= SSP_PATH || nameLength >= SSP_MAX_NAMES - names ||
            size > SL_MAX_BYTES || bytes() + SSP_ENTRY + nameLength + 1 + size > SL_MAX_BYTES)
            return false;
        ++count;
        names += uint32_t(nameLength + 1);
        data += uint32_t(size);
        return true;
    }
};

namespace detail {

class PackWriter {
public:
    PackWriter(const PackLayout &capacity, uint8_t *out)
        : capacity_(capacity), out_(out), names_(out ? entry(capacity.count) : nullptr),
          data_(SSP_HEADER + capacity.count * SSP_ENTRY + capacity.names) {}

    Result add(const char *name, size_t length, uint64_t size, bool dir, uint8_t *&body)
    {
        body = nullptr;
        const PackLayout used = used_;
        if (!used_.add(length, size)) return Result::Limit;
        if (!out_) return Result::Ok;
        if (used_.count > capacity_.count || used_.names > capacity_.names || used_.data > capacity_.data)
            return Result::Corrupt;
        uint8_t *record = entry(used.count);
        put(record, dir ? 0 : data_ + used.data, 8);
        put(record + 8, size, 8);
        put(record + 16, used.names, 4);
        put(record + 20, dir ? SSP_DIRECTORY : 0, 4);
        for (size_t i = 0; i <= length; ++i) names_[used.names + i] = uint8_t(name[i]);
        if (!dir) body = out_ + data_ + used.data;
        return Result::Ok;
    }

    Result finish(PackLayout &layout)
    {
        if (!out_) {
            layout = used_;
            return Result::Ok;
        }
        if (used_.count != capacity_.count || used_.names != capacity_.names || used_.data != capacity_.data)
            return Result::Corrupt;
        // Sort table entries in place. Name and payload areas stay where they were written.
        for (uint32_t i = used_.count / 2; i > 0; --i) sift(i - 1, used_.count);
        for (uint32_t i = used_.count; i > 1; --i) {
            swap(0, i - 1);
            sift(0, i - 1);
        }
        constexpr char magic[] = "SSCPACK1";
        for (unsigned i = 0; i < 8; ++i) out_[i] = uint8_t(magic[i]);
        uint32_t sum = 0;
        for (uint32_t i = SSP_HEADER; i < data_; ++i) sum += out_[i];
        put(out_ + 8, used_.count, 4);
        put(out_ + 12, used_.names, 4);
        put(out_ + 16, used_.bytes(), 8);
        put(out_ + 24, sum, 4);
        put(out_ + 28, 0, 4);
        SspPack parsed;
        return openPack(out_, used_.bytes(), parsed) ? Result::Ok : Result::Corrupt;
    }

private:
    static void put(uint8_t *p, uint64_t value, unsigned width)
    {
        for (unsigned i = 0; i < width; ++i, value >>= 8) p[i] = uint8_t(value);
    }

    uint8_t *entry(uint32_t i) const { return out_ + SSP_HEADER + i * SSP_ENTRY; }

    const uint8_t *name(uint32_t i) const
    {
        const uint8_t *p = entry(i) + 16;
        const uint32_t offset = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        return names_ + offset;
    }

    bool less(uint32_t i, uint32_t j) const
    {
        const uint8_t *a = name(i), *b = name(j);
        while (*a && *a == *b) { ++a; ++b; }
        return *a < *b;
    }

    void swap(uint32_t i, uint32_t j)
    {
        uint8_t *a = entry(i), *b = entry(j);
        for (unsigned k = 0; k < SSP_ENTRY; ++k) {
            const uint8_t byte = a[k];
            a[k] = b[k];
            b[k] = byte;
        }
    }

    void sift(uint32_t root, uint32_t count)
    {
        for (uint32_t child = 2 * root + 1; child < count; child = 2 * root + 1) {
            if (child + 1 < count && less(child, child + 1)) ++child;
            if (!less(root, child)) break;
            swap(root, child);
            root = child;
        }
    }

    const PackLayout &capacity_;
    uint8_t *const out_, *const names_;
    const uint32_t data_;
    PackLayout used_;
};

} // namespace detail

// Measure with out == nullptr, then build into a separate buffer of layout.bytes().
// The base pack and image must remain immutable between the two calls.
inline Result registryPack(Reader &image, const uint8_t *base, uint32_t baseBytes,
                           PackLayout &layout, uint8_t *out)
{
    if (out && (layout.count > SSP_MAX_ENTRIES || layout.names > SSP_MAX_NAMES || layout.data > SL_MAX_BYTES ||
                layout.bytes() > SL_MAX_BYTES))
        return Result::BadArgument;
    SspPack pack;
    if (!openPack(base, baseBytes, pack)) return Result::BadArgument;
    detail::PackWriter writer(layout, out);
    for (uint32_t i = 0; i < pack.count; ++i) {
        SspEntry entry;
        ssp_entry(&pack, i, &entry);
        if (registryPath(entry.name)) continue;
        size_t length = 0;
        while (length < SSP_PATH && entry.name[length]) ++length;
        uint8_t *body;
        const Result rc = writer.add(entry.name, length, entry.size, entry.flags == SSP_DIRECTORY, body);
        if (rc != Result::Ok) return rc;
        if (body)
            for (size_t j = 0; j < entry.size; ++j) body[j] = base[entry.offset + j];
    }
    constexpr const char *parents[] = {"/", "/mnt", "/mnt/vendor", "/mnt/vendor/persist", "/mnt/vendor/persist/sensors"};
    for (const char *parent : parents) {
        const int i = ssp_find(&pack, parent);
        if (i >= 0) {
            SspEntry existing;
            ssp_entry(&pack, uint32_t(i), &existing);
            if (existing.flags != SSP_DIRECTORY) return Result::Corrupt;
            continue;
        }
        size_t length = 0;
        while (parent[length]) ++length;
        uint8_t *body;
        const Result rc = writer.add(parent, length, 0, true, body);
        if (rc != Result::Ok) return rc;
    }
    const Result rc = walkRegistry(image, [&](const char *path, size_t length, const Inode *file) {
        uint8_t *body;
        const Result added = writer.add(path, length, file ? file->size() : 0, !file, body);
        return added == Result::Ok && body ? image.read(*file, 0, size_t(file->size()), body) : added;
    });
    return rc == Result::Ok ? writer.finish(layout) : rc;
}

} // namespace persist_ext4
#endif
