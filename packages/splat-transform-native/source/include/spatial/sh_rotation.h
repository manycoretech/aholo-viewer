#pragma once
#include <spatial/features.h>
#include <splat/splat.h>
#include <storage/schema.h>
#include <Eigen/Core>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

// ShCoefficients rotation factors ported from the existing implementation.
// Original formulas: https://github.com/andrewwillmott/sh-lib
namespace splat_transform::spatial {
class ShRotation {
public:
    explicit ShRotation(const Eigen::Matrix3f& rotation) {
        // First-order basis: (x, y, z) -> (y, -z, x).
        static const Eigen::Matrix3f basis { { 0, 1, 0 }, { 0, 0, -1 }, { 1, 0, 0 } };
        // Flatten tensor indices as a * dimension + b. These fixed maps retain
        // the signs, coefficient order and scalar polynomials of the original basis.
        static const Eigen::Matrix<float, 5, 9> projection2 = [] {
            const float h = std::sqrt(0.5f), q = std::sqrt(1.0f / 6);
            return Eigen::Matrix<float, 5, 9> {
                { 0, 0, h, 0, 0, 0, h, 0, 0 }, { 0, h, 0, h, 0, 0, 0, 0, 0 },
                { -q, 0, 0, 0, 2 * q, 0, 0, 0, -q }, { 0, 0, 0, 0, 0, h, 0, h, 0 },
                { -h, 0, 0, 0, 0, 0, 0, 0, h }
            };
        }();
        static const Eigen::Matrix<float, 9, 5> embedding2 = [] {
            const float h = std::sqrt(0.5f), q = std::sqrt(3.0f / 2);
            // Keep the original middle-column z^2 embedding; subtracting its
            // trace would only be equivalent for exactly orthogonal input matrices.
            return Eigen::Matrix<float, 9, 5> {
                { 0, 0, 0, 0, -h }, { 0, h, 0, 0, 0 }, { h, 0, 0, 0, 0 },
                { 0, h, 0, 0, 0 }, { 0, 0, q, 0, 0 }, { 0, 0, 0, h, 0 },
                { h, 0, 0, 0, 0 }, { 0, 0, 0, h, 0 }, { 0, 0, 0, 0, h }
            };
        }();
        static const Eigen::Matrix<float, 7, 15> projection3 = [] {
            Eigen::Matrix<float, 7, 15> result = Eigen::Matrix<float, 7, 15>::Zero();
            const float q = std::sqrt(1.0f / 6), a = std::sqrt(1.0f / 5), b = std::sqrt(1.0f / 60);
            const float c = std::sqrt(4.0f / 15), d = std::sqrt(1.0f / 10), e = std::sqrt(3.0f / 10);
            result(0, 4) = result(0, 10) = 0.5f;
            result(1, 3) = result(1, 5) = result(1, 11) = q;
            result(2, 2) = a;
            result(2, 4) = b;
            result(2, 6) = c;
            result(2, 10) = -b;
            result(3, 1) = result(3, 13) = -d;
            result(3, 7) = e;
            result(4, 0) = result(4, 14) = -b;
            result(4, 8) = c;
            result(4, 12) = a;
            result(5, 1) = -q;
            result(5, 9) = result(5, 13) = q;
            result(6, 0) = -0.5f;
            result(6, 14) = 0.5f;
            return result;
        }();
        static const Eigen::Matrix<float, 15, 7> embedding3 = [] {
            Eigen::Matrix<float, 15, 7> result = Eigen::Matrix<float, 15, 7>::Zero();
            result(0, 6) = -1;
            result(4, 0) = result(10, 0) = result(14, 6) = 1;
            result(5, 1) = result(9, 5) = std::sqrt(6.0f);
            result(6, 2) = result(8, 4) = std::sqrt(15.0f) / 2;
            result(7, 3) = std::sqrt(10.0f / 3);
            return result;
        }();
        this->sh1_.noalias() = basis * rotation * basis.transpose();
        this->sh2_.noalias() = projection2 * kronecker_product(this->sh1_, this->sh1_) * embedding2;
        this->sh3_.noalias() = projection3 * kronecker_product(this->sh1_, this->sh2_) * embedding3;
        // Orthonormal real Clebsch-Gordan projection from bands 1 x 3 onto band 4.
        // Rows are m=-4..4. Columns are (m1+1)*7 + (m3+3), in the same basis as sh1_ and sh3_.
        static const Eigen::Matrix<float, 9, 21> projection4 = [] {
            Eigen::Matrix<float, 9, 21> p = Eigen::Matrix<float, 9, 21>::Zero();
            const auto weight = [](float numerator) { return std::sqrt(numerator / 56.0f); };
            p(0, 6) = p(0, 14) = weight(28);
            p(1, 5) = p(1, 15) = weight(21);
            p(1, 7) = 0.5f;
            p(2, 4) = p(2, 16) = weight(15);
            p(2, 6) = weight(1);
            p(2, 8) = weight(24);
            p(2, 14) = -weight(1);
            p(3, 3) = weight(20);
            p(3, 5) = weight(3);
            p(3, 9) = weight(30);
            p(3, 15) = -weight(3);
            p(4, 2) = p(4, 18) = -weight(12);
            p(4, 10) = weight(32);
            p(5, 1) = p(5, 19) = -weight(3);
            p(5, 11) = weight(30);
            p(5, 17) = weight(20);
            p(6, 0) = p(6, 20) = -weight(1);
            p(6, 2) = -weight(15);
            p(6, 12) = weight(24);
            p(6, 18) = weight(15);
            p(7, 1) = -weight(21);
            p(7, 13) = 0.5f;
            p(7, 19) = weight(21);
            p(8, 0) = -weight(28);
            p(8, 20) = weight(28);
            return p;
        }();
        this->sh4_.noalias() =
            projection4 * kronecker_product(this->sh1_, this->sh3_) * projection4.transpose();
    }
    void apply_rest(std::span<float> sh_rest_row) const {
        const size_t count = sh_rest_row.size() / 3;
        if (count < 3) {
            return;
        }
        rotate_band<3>(sh_rest_row.data(), this->sh1_);
        if (count >= 8) {
            rotate_band<5>(sh_rest_row.data() + 3 * 3, this->sh2_);
        }
        if (count >= 15) {
            rotate_band<7>(sh_rest_row.data() + 8 * 3, this->sh3_);
        }
        if (count >= 24) {
            rotate_band<9>(sh_rest_row.data() + 15 * 3, this->sh4_);
        }
    }
    void apply(splat::ShCoefficients& sh) const {
        if (sh.size() <= 3) {
            return;
        }
        this->apply_rest(std::span<float>(sh.data() + 3, sh.size() - 3));
    }
    void apply(splat::Splat& cloud) const {
        if (cloud.empty() || cloud.sh_degree == 0) {
            return;
        }
        const uint64_t per_worker_bytes =
            static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * cloud.sh_count() * sizeof(float);
        splat_transform::detail::parallel_pages(
            cloud.page_count(), per_worker_bytes,
            [&](size_t page) {
                auto chunk = cloud.pin_write_chunk(page, splat::ColSH, false, storage::PinHint::Streaming);
                for (size_t local = 0; local < chunk.count(); ++local) {
                    this->apply_rest(chunk.sh_row(local));
                }
            },
            cloud.table().cache()
        );
    }

private:
    template<int R1, int C1, int R2, int C2>
    static Eigen::Matrix<float, R1 * R2, C1 * C2> kronecker_product(
        const Eigen::Matrix<float, R1, C1>& a, const Eigen::Matrix<float, R2, C2>& b
    ) {
        Eigen::Matrix<float, R1 * R2, C1 * C2> out;
        for (int j = 0; j < C1; ++j) {
            for (int i = 0; i < R1; ++i) {
                out.template block<R2, C2>(i * R2, j * C2) = a(i, j) * b;
            }
        }
        return out;
    }
    template<int32_t Size>
    static void rotate_band(float* base, const Eigen::Matrix<float, Size, Size>& rotation) {
        // Rows are coefficients, columns are RGB. Evaluate before overwriting input.
        Eigen::Map<Eigen::Matrix<float, Size, 3, Eigen::RowMajor>> coefficients(base);
        coefficients = (rotation * coefficients).eval();
    }
    Eigen::Matrix3f sh1_;
    Eigen::Matrix<float, 5, 5> sh2_;
    Eigen::Matrix<float, 7, 7> sh3_;
    Eigen::Matrix<float, 9, 9> sh4_;
};
} // namespace splat_transform::spatial
