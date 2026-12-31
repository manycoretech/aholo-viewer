export module splat_transform.voxel.brick_map;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;

namespace splat_transform::voxel {
export inline constexpr uint64_t FULL_BLOCK = std::numeric_limits<uint64_t>::max();

export template<uint32_t BrickSize>
concept ValidBrickSize = BrickSize >= 4 && BrickSize % 4 == 0;

// BrickSize is the side length in voxels. Coordinates address 4³-voxel blocks.
export template<uint32_t BrickSize = 16>
    requires ValidBrickSize<BrickSize>
class BrickMap {
public:
    static constexpr uint32_t VOXEL_SIDE = BrickSize;
    static constexpr int32_t BLOCK_SIDE = BrickSize / 4;
    static constexpr size_t BLOCK_CAPACITY = static_cast<size_t>(BLOCK_SIDE) * BLOCK_SIDE * BLOCK_SIDE;
    using Masks = std::array<uint64_t, BLOCK_CAPACITY>;

    explicit BrickMap(Eigen::Vector3i blocks = Eigen::Vector3i::Zero())
        : blocks_(blocks), dimensions_((blocks.array() + BLOCK_SIDE - 1) / BLOCK_SIDE),
          directory_(static_cast<size_t>(this->dimensions_.x()) * this->dimensions_.y() * this->dimensions_.z(), EMPTY) {
    }

    uint32_t brick_index(Eigen::Vector3i block) const {
        const auto x = static_cast<uint32_t>(block.x()) / BLOCK_SIDE;
        const auto y = static_cast<uint32_t>(block.y()) / BLOCK_SIDE;
        const auto z = static_cast<uint32_t>(block.z()) / BLOCK_SIDE;
        return x + this->dimensions_.x() * (y + this->dimensions_.y() * z);
    }

    uint64_t get(Eigen::Vector3i block) const {
        const auto slot = this->directory_[this->brick_index(block)];
        const auto bits = slot == EMPTY   ? uint64_t { 0 }
                          : slot == SOLID ? FULL_BLOCK
                                          : this->pool_[slot].masks[local_index(block)];
        return bits ^ this->background_;
    }

    bool is_brick_zero(Eigen::Vector3i block) const {
        const auto slot = this->directory_[this->brick_index(block)];
        return (slot == EMPTY && this->background_ == 0) || (slot == SOLID && this->background_ == FULL_BLOCK);
    }

    void set(Eigen::Vector3i block, uint64_t mask) {
        const auto owner = this->brick_index(block);
        auto& slot = this->directory_[owner];
        mask ^= this->background_;
        if (slot >= SOLID) {
            const uint64_t uniform = slot == SOLID ? FULL_BLOCK : 0;
            if (mask == uniform) {
                return;
            }
            const auto valid = this->valid_blocks(this->origin(owner));
            auto& brick = this->pool_.emplace_back();
            brick.owner = owner;
            brick.masks.fill(uniform);
            brick.bits = uniform ? OccupancyBits { valid, {} } : OccupancyBits { {}, valid };
            slot = static_cast<uint32_t>(this->pool_.size() - 1);
        }
        auto& brick = this->pool_[slot];
        const auto i = local_index(block);
        brick.masks[i] = mask;
        brick.bits.nonempty.set(i, mask != 0);
        brick.bits.nonfull.set(i, mask != FULL_BLOCK);
        if ((mask == 0 && brick.bits.nonempty.empty()) || (mask == FULL_BLOCK && brick.bits.nonfull.empty())) {
            const auto uniform = mask ? SOLID : EMPTY;
            if (slot != this->pool_.size() - 1) {
                brick = std::move(this->pool_.back());
                this->directory_[brick.owner] = slot;
            }
            this->pool_.pop_back();
            slot = uniform;
        }
    }

    uint64_t background() const { return this->background_; }
    void invert() { this->background_ = ~this->background_; }

    bool empty() const {
        const auto empty_slot = this->background_ ? SOLID : EMPTY;
        return this->pool_.empty() &&
               std::ranges::all_of(this->directory_, [empty_slot](uint32_t slot) { return slot == empty_slot; });
    }

    size_t occupied_blocks() const {
        size_t count = 0;
        this->visit_bricks(0, [&](Eigen::Vector3i, const BlockBits& bits, const Brick*) { count += bits.count(); });
        return count;
    }

    uint64_t voxel_count() const {
        uint64_t count = 0;
        this->visit_bricks(0, [&](Eigen::Vector3i, const BlockBits& bits, const Brick* brick) {
            if (!brick) {
                count += 64 * bits.count();
            } else {
                bits.for_each([&](size_t i) { count += std::popcount(brick->masks[i] ^ this->background_); });
            }
        });
        return count;
    }

    bool operator==(const BrickMap& other) const {
        if (this->blocks_ != other.blocks_ || this->occupied_blocks() != other.occupied_blocks()) {
            return false;
        }
        bool equal = true;
        this->for_each_block(0, [&](Eigen::Vector3i p, uint64_t bits) { equal &= bits == other.get(p); });
        return equal;
    }

    // Each source brick has a unique directory index. Classify first so the
    // final pool is allocated once and workers can write disjoint bricks.
    template<typename IndexAt, typename MasksAt>
    void assign_bricks(size_t count, IndexAt index_at, MasksAt masks_at) {
        struct Entry {
            uint32_t index, slot;
            OccupancyBits bits;
        };
        std::vector<Entry> entries(count);
        utility::threading::parallel_chunks(count, 256, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                auto& entry = entries[i];
                entry.index = index_at(i);
                entry.bits = classify(masks_at(i), this->valid_blocks(this->origin(entry.index)));
            }
        });
        uint32_t mixed = 0;
        for (auto& entry : entries) {
            entry.slot = entry.bits.nonempty.empty() ? EMPTY : entry.bits.nonfull.empty() ? SOLID
                                                                                          : mixed++;
        }
        std::vector<Brick> pool(mixed);
        utility::threading::parallel_chunks(count, 256, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                const auto& entry = entries[i];
                if (entry.slot < SOLID) {
                    pool[entry.slot] = { masks_at(i), entry.bits, entry.index };
                }
            }
        });
        std::ranges::fill(this->directory_, EMPTY);
        for (const auto& entry : entries) {
            this->directory_[entry.index] = entry.slot;
        }
        this->pool_ = std::move(pool);
        this->background_ = 0;
    }

    // Skip either empty or fully occupied blocks. Order within and between
    // bricks is spatial; callers needing linear block order sort explicitly.
    template<typename F>
    void for_each_block(uint64_t skip, F&& visit) const {
        this->visit_bricks(skip, [&](Eigen::Vector3i base, const BlockBits& bits, const Brick* brick) {
            bits.for_each([&](size_t i) {
                const Eigen::Vector3i local { static_cast<int32_t>(i % BLOCK_SIDE),
                    static_cast<int32_t>((i / BLOCK_SIDE) % BLOCK_SIDE),
                    static_cast<int32_t>(i / BLOCK_SIDE / BLOCK_SIDE) };
                visit(base + local, brick ? brick->masks[i] ^ this->background_ : ~skip);
            });
        });
    }

private:
    static constexpr uint32_t EMPTY = std::numeric_limits<uint32_t>::max();
    static constexpr uint32_t SOLID = EMPTY - 1;
    struct BlockBits {
        std::array<uint64_t, (BLOCK_CAPACITY + 63) / 64> words {};
        void set(size_t i, bool value) {
            const uint64_t bit = uint64_t { 1 } << (i % 64);
            auto& word = this->words[i / 64];
            word = value ? word | bit : word & ~bit;
        }
        bool empty() const {
            return std::ranges::all_of(this->words, [](uint64_t word) { return word == 0; });
        }
        size_t count() const {
            size_t total = 0;
            for (auto word : this->words) {
                total += std::popcount(word);
            }
            return total;
        }
        template<typename F>
        void for_each(F&& visit) const {
            for (size_t i = 0; i < this->words.size(); ++i) {
                for (auto bits = this->words[i]; bits; bits &= bits - 1) {
                    visit(i * 64 + std::countr_zero(bits));
                }
            }
        }
    };
    struct OccupancyBits {
        BlockBits nonempty, nonfull; // Padded slots belong to neither set.
    };
    struct Brick {
        Masks masks;
        OccupancyBits bits;
        uint32_t owner;
    };
    static size_t local_index(Eigen::Vector3i p) {
        const auto x = static_cast<uint32_t>(p.x()) % BLOCK_SIDE;
        const auto y = static_cast<uint32_t>(p.y()) % BLOCK_SIDE;
        const auto z = static_cast<uint32_t>(p.z()) % BLOCK_SIDE;
        return x + static_cast<size_t>(BLOCK_SIDE) * (y + static_cast<size_t>(BLOCK_SIDE) * z);
    }

    Eigen::Vector3i origin(uint32_t index) const {
        const auto row = index / this->dimensions_.x();
        return Eigen::Vector3i(
                   index % this->dimensions_.x(), row % this->dimensions_.y(), row / this->dimensions_.y()
               ) *
               BLOCK_SIDE;
    }

    BlockBits valid_blocks(Eigen::Vector3i base) const {
        const Eigen::Vector3i extent = (this->blocks_ - base).cwiseMin(BLOCK_SIDE);
        BlockBits valid;
        if ((extent.array() == BLOCK_SIDE).all()) {
            valid.words.fill(FULL_BLOCK);
            if constexpr (BLOCK_CAPACITY % 64 != 0) {
                valid.words.back() >>= 64 - BLOCK_CAPACITY % 64;
            }
            return valid;
        }
        for (int32_t z = 0; z < extent.z(); ++z) {
            for (int32_t y = 0; y < extent.y(); ++y) {
                for (int32_t x = 0; x < extent.x(); ++x) {
                    valid.set(local_index({ x, y, z }), true);
                }
            }
        }
        return valid;
    }

    static OccupancyBits classify(const Masks& masks, const BlockBits& valid) {
        OccupancyBits bits;
        for (size_t word = 0; word < valid.words.size(); ++word) {
            uint64_t nonempty = 0, nonfull = 0;
            const size_t start = word * 64;
            const size_t count = std::min<size_t>(64, BLOCK_CAPACITY - start);
            for (size_t i = 0; i < count; ++i) {
                const auto mask = masks[start + i];
                // MSVC 19.52 on ARM64 miscompiles shifting both comparison results by i.
                const uint64_t bit = uint64_t { 1 } << i;
                nonempty |= mask != 0 ? bit : 0;
                nonfull |= mask != FULL_BLOCK ? bit : 0;
            }
            bits.nonempty.words[word] = nonempty & valid.words[word];
            bits.nonfull.words[word] = nonfull & valid.words[word];
        }
        return bits;
    }

    template<typename F>
    void visit_bricks(uint64_t skip, F&& visit) const {
        const bool skip_solid = (skip ^ this->background_) == FULL_BLOCK;
        const auto skipped = skip_solid ? SOLID : EMPTY;
        for (uint32_t i = 0; i < this->directory_.size(); ++i) {
            const auto slot = this->directory_[i];
            if (slot != skipped) {
                const auto base = this->origin(i);
                const auto* brick = slot < SOLID ? &this->pool_[slot] : nullptr;
                if (brick) {
                    visit(base, skip_solid ? brick->bits.nonfull : brick->bits.nonempty, brick);
                } else {
                    visit(base, this->valid_blocks(base), nullptr);
                }
            }
        }
    }

    Eigen::Vector3i blocks_, dimensions_;
    std::vector<uint32_t> directory_;
    std::vector<Brick> pool_;
    uint64_t background_ = 0;
};
} // namespace splat_transform::voxel
