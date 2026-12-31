module;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 5202)
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wglobal-module"
#endif
namespace Eigen {              // NOLINT(readability-identifier-naming)
extern const int Dynamic;      // NOLINT(readability-identifier-naming)
extern const int DynamicIndex; // NOLINT(readability-identifier-naming)
extern const int Undefined;    // NOLINT(readability-identifier-naming)
extern const int Infinity;     // NOLINT(readability-identifier-naming)
extern const int HugeCost;     // NOLINT(readability-identifier-naming)
} // namespace Eigen
#ifdef _MSC_VER
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#endif
#include <Eigen/Dense>
export module splat_transform.third_party.eigen;

export namespace Eigen { // NOLINT(readability-identifier-naming)
using Eigen::AlignedBox;
using Eigen::AlignedBox3f;
using Eigen::AlignmentType;
using Eigen::AngleAxis;
using Eigen::AngleAxisf;
using Eigen::Array;
using Eigen::ArrayBase;
using Eigen::AutoAlign;
using Eigen::ColMajor;
using Eigen::ComputationInfo;
using Eigen::DenseBase;
using Eigen::DontAlign;
using Eigen::Dynamic;
using Eigen::DynamicIndex;
using Eigen::EigenBase;
using Eigen::HugeCost;
using Eigen::Index;
using Eigen::Infinity;
using Eigen::InvalidInput;
using Eigen::Map;
using Eigen::Matrix;
using Eigen::Matrix3d;
using Eigen::Matrix3f;
using Eigen::Matrix4f;
using Eigen::MatrixBase;
using Eigen::MatrixXd;
using Eigen::NaNPropagationOptions;
using Eigen::NoChange;
using Eigen::NoChange_t;
using Eigen::NoConvergence;
using Eigen::NumericalIssue;
using Eigen::PropagateFast;
using Eigen::PropagateNaN;
using Eigen::PropagateNumbers;
using Eigen::Quaternion;
using Eigen::QuaternionBase;
using Eigen::Quaterniond;
using Eigen::Quaternionf;
using Eigen::Ref;
using Eigen::RotationBase;
using Eigen::RowMajor;
using Eigen::RowVectorXf;
using Eigen::SelfAdjointEigenSolver;
using Eigen::StorageOptions;
using Eigen::Success;
using Eigen::Unaligned;
using Eigen::Undefined;
using Eigen::Vector2f;
using Eigen::Vector2i;
using Eigen::Vector3d;
using Eigen::Vector3f;
using Eigen::Vector3i;
using Eigen::Vector4f;

namespace internal { // NOLINT(readability-identifier-naming)
using Eigen::internal::apply_block_householder_on_the_left;
using Eigen::internal::call_assignment;
using Eigen::internal::call_assignment_no_alias;
using Eigen::internal::call_assignment_no_alias_no_transpose;
using Eigen::internal::call_restricted_packet_assignment_no_alias;
using Eigen::internal::make_block_householder_triangular_factor;
} // namespace internal
} // namespace Eigen
