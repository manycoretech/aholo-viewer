#pragma once

static const float LOD_FLT_MAX = 3.402823466e+38f;
static const float LOD_LOG_TWO_PI_1_5 = 2.7568156f;   // ln((2 * pi)^1.5)
static const float LOD_LOG_MASS_FLOOR = -27.6310211f; // ln(1e-12)
static const float LOD_LOG_FOUR_PI = 2.5310242f;      // ln(4 * pi)
static const float LOD_LOG_THREE = 1.0986123f;        // ln(3)
static const float LOD_KNUD_P = 1.6075f;
static const float LOD_INV_KNUD_P = 1.0f / 1.6075f;
static const float LOD_OPACITY_PRUNE = 0.005f;

bool is_finite_f32(float x) {
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

bool is_finite_f3(float3 v) {
    return is_finite_f32(v.x) && is_finite_f32(v.y) && is_finite_f32(v.z);
}

float max3_f32(float3 v) {
    return max(v.x, max(v.y, v.z));
}

uint float_to_sortable_u32(float f) {
    uint bits = asuint(f);
    if ((bits & 0x7FFFFFFFu) == 0u) {
        bits = 0u;
    }
    uint mask = ((bits & 0x80000000u) != 0u) ? 0xFFFFFFFFu : 0x80000000u;
    return bits ^ mask;
}

float sortable_u32_to_float(uint s) {
    uint mask = ((s & 0x80000000u) != 0u) ? 0x80000000u : 0xFFFFFFFFu;
    return asfloat(s ^ mask);
}

uint cost_to_sortable_key(float cost) {
    if (!is_finite_f32(cost)) {
        return 0xFFFFFFFFu;
    }
    return min(float_to_sortable_u32(cost), 0xFFFFFFFEu);
}

uint expand_bits_10(uint x) {
    x &= 0x3FFu;
    x = (x ^ (x << 16u)) & 0xFF0000FFu;
    x = (x ^ (x << 8u)) & 0x0300F00Fu;
    x = (x ^ (x << 4u)) & 0x030C30C3u;
    return (x ^ (x << 2u)) & 0x09249249u;
}

uint quantize_morton_axis(float v, float lo, float scale) {
    float scaled = (v - lo) * scale;
    if (!is_finite_f32(scaled)) {
        return 0u;
    }
    return uint(clamp(scaled, 0.0f, 1023.0f));
}

uint encode_morton_30(float3 p, float3 bmin, float3 scale) {
    uint qx = quantize_morton_axis(p.x, bmin.x, scale.x);
    uint qy = quantize_morton_axis(p.y, bmin.y, scale.y);
    uint qz = quantize_morton_axis(p.z, bmin.z, scale.z);
    return expand_bits_10(qx) | (expand_bits_10(qy) << 1u) | (expand_bits_10(qz) << 2u);
}

float log1p_pos_f32(float z) {
    if (z < 1e-3f) {
        return z * mad(z, mad(z, 1.0f / 3.0f, -0.5f), 1.0f);
    }
    float u = 1.0f + z;
    return log(u) * (z / (u - 1.0f));
}

float softplus_f32(float x) {
    if (x > 20.0f) {
        return x;
    }
    if (x < -20.0f) {
        return exp(x);
    }
    return log1p_pos_f32(exp(x));
}

float log_add_exp_f32(float a, float b) {
    float hi = max(a, b);
    float lo = min(a, b);
    if (hi == lo) {
        return hi + 0.69314718f;
    }
    float df = lo - hi;
    return (df < -20.0f) ? hi : (hi + log1p_pos_f32(exp(df)));
}

float hypot2_f32(float x, float y) {
    float ax = abs(x);
    float ay = abs(y);
    float hi = max(ax, ay);
    float lo = min(ax, ay);
    if (hi <= 1e-38f) {
        return 0.0f;
    }
    float r = lo / hi;
    return hi * sqrt(mad(r, r, 1.0f));
}

float hypot_cov_axis(float s_abs) {
    return (s_abs >= 1e4f) ? s_abs : sqrt(mad(s_abs, s_abs, 1e-8f));
}

float3 safe_hypot_std(float3 scale, out float3 s_abs_out) {
    float3 clean = float3(
        is_finite_f32(scale.x) ? abs(scale.x) : 1e-30f,
        is_finite_f32(scale.y) ? abs(scale.y) : 1e-30f,
        is_finite_f32(scale.z) ? abs(scale.z) : 1e-30f
    );
    s_abs_out = clamp(clean, 1e-30f, 1e30f);
    return float3(hypot_cov_axis(s_abs_out.x), hypot_cov_axis(s_abs_out.y), hypot_cov_axis(s_abs_out.z));
}

float compute_log_mass(float3 s_abs, float opacity) {
    float op = is_finite_f32(opacity) ? max(opacity, 1e-12f) : 1e-12f;
    float log_raw = LOD_LOG_TWO_PI_1_5 + log(op) + (log(s_abs.x) + log(s_abs.y) + log(s_abs.z));
    return log_add_exp_f32(log_raw, LOD_LOG_MASS_FLOOR);
}

float4 normalize_quat_safe(float4 q) {
    if (!is_finite_f32(q.x) || !is_finite_f32(q.y) || !is_finite_f32(q.z) || !is_finite_f32(q.w)) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }
    float max_c = max(max(abs(q.x), abs(q.y)), max(abs(q.z), abs(q.w)));
    if (max_c > 1e15f || (max_c < 1e-15f && max_c > 0.0f)) {
        q *= (1.0f / max_c);
    }
    float qn2 = dot(q, q);
    return (qn2 > 1e-30f) ? (q * rsqrt(qn2)) : float4(0.0f, 0.0f, 0.0f, 1.0f);
}

float4 quat_mul(float4 a, float4 b) {
    return float4(
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    );
}

float3x3 quat_to_rot(float4 q) {
    float xx = q.x * q.x;
    float yy = q.y * q.y;
    float zz = q.z * q.z;
    float xy = q.x * q.y;
    float xz = q.x * q.z;
    float yz = q.y * q.z;
    float wx = q.w * q.x;
    float wy = q.w * q.y;
    float wz = q.w * q.z;
    return float3x3(
        float3(1.0f - 2.0f * (yy + zz), 2.0f * (xy - wz), 2.0f * (xz + wy)),
        float3(2.0f * (xy + wz), 1.0f - 2.0f * (xx + zz), 2.0f * (yz - wx)),
        float3(2.0f * (xz - wy), 2.0f * (yz + wx), 1.0f - 2.0f * (xx + yy))
    );
}

// Sterbenz-exact relative rotation Q_rel = R(qa)^T * R(qb) = R(qa* (x) qb).
float3x3 relative_rot_sterbenz(float4 qa, float4 qb) {
    float d_ab = dot(qa, qb);
    float4 qb_al = (d_ab >= 0.0f) ? qb : -qb;
    float4 dq = qb_al - qa;
    float3 av = qa.xyz;
    float3 dv = dq.xyz;
    float3 v_rel = qa.w * dv - dq.w * av - cross(av, dv);
    float v2 = dot(v_rel, v_rel);
    if (v2 <= 0.5f) {
        float w_rel = sqrt(saturate(1.0f - v2));
        return quat_to_rot(float4(v_rel, w_rel));
    }
    return quat_to_rot(normalize_quat_safe(float4(v_rel, abs(d_ab))));
}

float col_scaled_norm_7(float B[7][3], uint start_row, uint col) {
    float mc = 0.0f;
    for (uint r = start_row; r < 7u; ++r) {
        mc = max(mc, abs(B[r][col]));
    }
    if (mc <= 0.0f) {
        return 0.0f;
    }
    float inv_mc = 1.0f / mc;
    float sum2 = 0.0f;
    for (uint r = start_row; r < 7u; ++r) {
        float t = B[r][col] * inv_mc;
        sum2 = mad(t, t, sum2);
    }
    return mc * sqrt(sum2);
}

// Evaluates pure-FP32 NanoGS geometric KL + entropy cost on canonical pair (i, j).
float eval_nanogs_geo_cost(
    float3 mean_i,
    float3 sv_i,
    float log_mass_i,
    float4 q_i,
    float3x3 R_i,
    float3 local_off_i,
    float3 mean_j,
    float3 sv_j,
    float log_mass_j,
    float4 q_j,
    float3x3 R_j,
    float3 local_off_j,
    float s0_norm2
) {
    if (!is_finite_f3(mean_i) || !is_finite_f3(mean_j)) {
        return asfloat(0x7FC00000u);
    }

    float eta = clamp(log_mass_i - log_mass_j, LOD_LOG_MASS_FLOOR, -LOD_LOG_MASS_FLOOR);
    float pi = 1.0f / (1.0f + exp(-eta));
    float pj = 1.0f / (1.0f + exp(eta));
    float log_pi = -softplus_f32(-eta);
    float log_pj = -softplus_f32(eta);

    float3 delta = mean_i - mean_j;
    float3 z_ij = mul(transpose(R_j), delta + local_off_i) / sv_j;
    float q_ij = dot(z_ij, z_ij);
    float3 z_ji = mul(transpose(R_i), local_off_j - delta) / sv_i;
    float q_ji = dot(z_ji, z_ji);

    bool a_is_i = (max3_f32(sv_i) >= max3_f32(sv_j));
    float pa = a_is_i ? pi : pj;
    float pb = a_is_i ? pj : pi;
    float3 sva = a_is_i ? sv_i : sv_j;
    float3 svb = a_is_i ? sv_j : sv_i;
    float4 qa = a_is_i ? q_i : q_j;
    float4 qb = a_is_i ? q_j : q_i;
    float3x3 R_a = a_is_i ? R_i : R_j;

    float sqrt_papb = sqrt(pa * pb);
    float s_ref = max(max(max3_f32(sva), max3_f32(svb)), max(sqrt_papb * max3_f32(abs(delta)), 1e-4f));
    float inv_sr = 1.0f / s_ref;
    float3 sva_n = sva * inv_sr;
    float3 svb_n = svb * inv_sr;
    float eps_n = 1e-4f * inv_sr;
    float sqrt_pa = sqrt(pa);
    float sqrt_pb = sqrt(pb);

    float3x3 Q_rel = relative_rot_sterbenz(qa, qb);
    float3 d_local = mul(transpose(R_a), delta * (sqrt_papb * inv_sr));

    float B[7][3];
    [unroll] for (uint r = 0u; r < 7u; ++r) {
        [unroll] for (uint c = 0u; c < 3u; ++c) {
            B[r][c] = 0.0f;
        }
    }
    B[0][0] = hypot2_f32(sqrt_pa * sva_n.x, eps_n);
    B[1][1] = hypot2_f32(sqrt_pa * sva_n.y, eps_n);
    B[2][2] = hypot2_f32(sqrt_pa * sva_n.z, eps_n);

    float sb0 = sqrt_pb * svb_n.x;
    float sb1 = sqrt_pb * svb_n.y;
    float sb2 = sqrt_pb * svb_n.z;
    B[3][0] = sb0 * Q_rel[0][0];
    B[3][1] = sb0 * Q_rel[1][0];
    B[3][2] = sb0 * Q_rel[2][0];
    B[4][0] = sb1 * Q_rel[0][1];
    B[4][1] = sb1 * Q_rel[1][1];
    B[4][2] = sb1 * Q_rel[2][1];
    B[5][0] = sb2 * Q_rel[0][2];
    B[5][1] = sb2 * Q_rel[1][2];
    B[5][2] = sb2 * Q_rel[2][2];
    B[6][0] = d_local.x;
    B[6][1] = d_local.y;
    B[6][2] = d_local.z;

    float r_diag[3];
    r_diag[0] = 0.0f;
    r_diag[1] = 0.0f;
    r_diag[2] = 0.0f;

    [unroll] for (uint k = 0u; k < 3u; ++k) {
        uint best_c = k;
        float best_n = -1.0f;
        for (uint c = k; c < 3u; ++c) {
            float nc = col_scaled_norm_7(B, k, c);
            if (nc > best_n) {
                best_n = nc;
                best_c = c;
            }
        }
        if (best_c != k) {
            for (uint r = k; r < 7u; ++r) {
                float tmp = B[r][k];
                B[r][k] = B[r][best_c];
                B[r][best_c] = tmp;
            }
        }
        float mc = 0.0f;
        for (uint r = k; r < 7u; ++r) {
            mc = max(mc, abs(B[r][k]));
        }
        if (mc <= 0.0f) {
            r_diag[k] = 0.0f;
            continue;
        }
        float inv_mc = 1.0f / mc;
        float u_vec[7];
        [unroll] for (uint r0 = 0u; r0 < 7u; ++r0) {
            u_vec[r0] = 0.0f;
        }
        float sum2 = 0.0f;
        for (uint r = k; r < 7u; ++r) {
            float ur = B[r][k] * inv_mc;
            u_vec[r] = ur;
            sum2 = mad(ur, ur, sum2);
        }
        float u_len = sqrt(sum2);
        r_diag[k] = mc * u_len;
        if (k < 2u) {
            u_vec[k] = (u_vec[k] >= 0.0f) ? (u_vec[k] + u_len) : (u_vec[k] - u_len);
            float inv_v2 = 1.0f / (u_len * abs(u_vec[k]));
            for (uint col = k + 1u; col < 3u; ++col) {
                float dot_ub = 0.0f;
                for (uint r2 = k; r2 < 7u; ++r2) {
                    dot_ub = mad(u_vec[r2], B[r2][col], dot_ub);
                }
                float tau = dot_ub * inv_v2;
                for (uint r3 = k; r3 < 7u; ++r3) {
                    B[r3][col] -= tau * u_vec[r3];
                }
            }
        }
    }

    float lsr = log(s_ref);
    float lsv_i = (log(sv_i.x) - lsr) + (log(sv_i.y) - lsr) + (log(sv_i.z) - lsr);
    float lsv_j = (log(sv_j.x) - lsr) + (log(sv_j.y) - lsr) + (log(sv_j.z) - lsr);
    float half_dld_ij = lsv_i - lsv_j;

    float ei_tilde = log_add_exp_f32(log_pi - 0.5f * s0_norm2, log_pj - 0.5f * q_ij + half_dld_ij);
    float ej_tilde = log_add_exp_f32(log_pi - 0.5f * q_ji - half_dld_ij, log_pj - 0.5f * s0_norm2);
    float log_r_sum = log(max(r_diag[0], 1e-30f)) + log(max(r_diag[1], 1e-30f)) + log(max(r_diag[2], 1e-30f));

    return 1.5f + pi * ei_tilde + pj * ej_tilde + log_r_sum - (pi * lsv_i + pj * lsv_j);
}

// Overflow/underflow-free Knud Thomsen ellipsoid log(surface area) across 1e-35 .. 1e+35.
bool try_log_area(float3 scale, out float log_area_out) {
    log_area_out = -1e30f;
    if (!is_finite_f3(scale)) {
        return false;
    }
    float3 sa = abs(scale);
    float hi = max(sa.x, max(sa.y, sa.z));
    float lo = min(sa.x, min(sa.y, sa.z));
    float mid = (sa.x + sa.y + sa.z) - hi - lo;
    if (hi <= 0.0f || mid <= 0.0f) {
        return false;
    }
    float l_hi = log(max(hi, 1e-38f));
    float l_mid = log(max(mid, 1e-38f));
    float lp0 = l_hi + l_mid; // largest pairwise product
    float term = 1.0f;
    if (lo > 0.0f) {
        float l_lo = log(max(lo, 1e-38f));
        float d1 = (l_hi + l_lo) - lp0;
        float d2 = (l_mid + l_lo) - lp0;
        if (d1 > -50.0f) {
            term += exp(LOD_KNUD_P * d1);
        }
        if (d2 > -50.0f) {
            term += exp(LOD_KNUD_P * d2);
        }
    }
    log_area_out = LOD_LOG_FOUR_PI + lp0 + (log(term) - LOD_LOG_THREE) * LOD_INV_KNUD_P;
    return is_finite_f32(log_area_out);
}

void compute_area_weights(
    float3 scale_u,
    float op_u,
    float3 scale_v,
    float op_v,
    out float w0,
    out float w1,
    out float log_total_weight,
    out bool has_positive_weight
) {
    float la_u = -1e30f;
    float la_v = -1e30f;
    bool ok_u = try_log_area(scale_u, la_u) && is_finite_f32(op_u) && (op_u > 0.0f);
    bool ok_v = try_log_area(scale_v, la_v) && is_finite_f32(op_v) && (op_v > 0.0f);
    if (ok_u && ok_v) {
        float lw_u = la_u + log(max(op_u, 1e-38f));
        float lw_v = la_v + log(max(op_v, 1e-38f));
        float d_lw = clamp(lw_u - lw_v, -80.0f, 80.0f);
        w0 = 1.0f / (1.0f + exp(-d_lw));
        w1 = 1.0f / (1.0f + exp(d_lw));
        log_total_weight = log_add_exp_f32(lw_u, lw_v);
        has_positive_weight = true;
    } else if (ok_u) {
        w0 = 1.0f;
        w1 = 0.0f;
        log_total_weight = la_u + log(max(op_u, 1e-38f));
        has_positive_weight = true;
    } else if (ok_v) {
        w0 = 0.0f;
        w1 = 1.0f;
        log_total_weight = la_v + log(max(op_v, 1e-38f));
        has_positive_weight = true;
    } else {
        w0 = 0.5f;
        w1 = 0.5f;
        log_total_weight = -1e30f;
        has_positive_weight = false;
    }
}

void jacobi_step_7x3(inout float G[7][3], inout float4 q_out, uint p, uint r, uint axis, float sgn) {
    float a_pp = 0.0f;
    float a_rr = 0.0f;
    float a_pr = 0.0f;
    [unroll] for (uint i = 0u; i < 7u; ++i) {
        float gp = G[i][p];
        float gr = G[i][r];
        a_pp = mad(gp, gp, a_pp);
        a_rr = mad(gr, gr, a_rr);
        a_pr = mad(gp, gr, a_pr);
    }
    float tol = 1e-15f * sqrt(max(a_pp * a_rr, 0.0f));
    if (abs(a_pr) <= max(tol, 1e-30f)) {
        return;
    }
    float diff = a_rr - a_pp;
    float two_apr = 2.0f * a_pr;
    float t = 0.0f;
    if (abs(diff) > 1e10f * abs(two_apr)) {
        t = a_pr / diff;
    } else {
        float tau = diff / two_apr;
        float sgn_tau = (tau >= 0.0f) ? 1.0f : -1.0f;
        t = sgn_tau / (abs(tau) + sqrt(mad(tau, tau, 1.0f)));
    }
    float c = rsqrt(mad(t, t, 1.0f));
    float s = t * c;
    [unroll] for (uint row = 0u; row < 7u; ++row) {
        float g_ip = G[row][p];
        float g_ir = G[row][r];
        G[row][p] = c * g_ip - s * g_ir;
        G[row][r] = s * g_ip + c * g_ir;
    }
    float ch = sqrt(0.5f * (1.0f + c));
    float sh = (ch > 0.0f) ? (sgn * (s / (2.0f * ch))) : 0.0f;
    float4 qj = float4(
        (axis == 0u) ? sh : 0.0f,
        (axis == 1u) ? sh : 0.0f,
        (axis == 2u) ? sh : 0.0f,
        ch
    );
    q_out = quat_mul(q_out, qj);
}
