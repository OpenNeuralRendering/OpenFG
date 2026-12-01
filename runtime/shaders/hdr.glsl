// SPDX-License-Identifier: GPL-3.0-or-later
// scRGB (linear BT.709, 1.0 = 80 nits) <-> PQ (SMPTE ST 2084) on BT.2020 primaries. The chain was made for display
// referred 0..1 values (SDR); an scRGB frame is worked on in PQ, which is perceptual like the SDR curves and keeps
// the wide gamut (negative scRGB values are inside BT.2020).
const float PQ_M1 = 0.1593017578125, PQ_M2 = 78.84375, PQ_C1 = 0.8359375, PQ_C2 = 18.8515625, PQ_C3 = 18.6875;
const mat3 TO2020 = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950);
const mat3 TO709 = mat3(1.6604910, -0.1245505, -0.0181508, -0.5876411, 1.1328999, -0.1005789, -0.0728499, -0.0083494, 1.1187297);

vec3 scrgb_to_pq(vec3 c) {
    vec3 y = clamp(TO2020 * c * (80.0 / 10000.0), 0.0, 1.0);
    vec3 p = pow(y, vec3(PQ_M1));
    return pow((PQ_C1 + PQ_C2 * p) / (1.0 + PQ_C3 * p), vec3(PQ_M2));
}

vec3 pq_to_scrgb(vec3 e) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / PQ_M2));
    vec3 y = pow(max(p - PQ_C1, 0.0) / (PQ_C2 - PQ_C3 * p), vec3(1.0 / PQ_M1));
    return TO709 * y * (10000.0 / 80.0);
}

// SDR-like working space for scRGB (xfer 2: BT.709, 3: BT.2020): paper white (200 nits, 2.5 in scRGB) at code 0.85
// on the sRGB curve, highlights above it compressed into 0.85..1 (same slope at the knee). The chain was made for SDR
// codes; PQ puts the SDR range into 0..0.58.
const float KN = 0.85, KG = 2.4885, PW = 2.5;
float srgb_oetf(float x) { return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055; }
float srgb_eotf(float e) { return e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4); }
float knee_enc(float y) { y = max(y, 0.0); return y <= 1.0 ? KN * srgb_oetf(y) : KN + (1.0 - KN) * (1.0 - 1.0 / (1.0 + (y - 1.0) * KG)); }
float knee_dec(float e) {
    e = clamp(e, 0.0, 1.0);
    if (e <= KN) return srgb_eotf(e / KN);
    float u = min((e - KN) / (1.0 - KN), 0.999);
    return 1.0 + (1.0 / (1.0 - u) - 1.0) / KG;
}
vec3 scrgb_to_work(vec3 c, int xfer) {
    if (xfer == 1) return scrgb_to_pq(c);
    vec3 y = (xfer == 3 ? TO2020 * c : c) / PW;
    return vec3(knee_enc(y.x), knee_enc(y.y), knee_enc(y.z));
}
vec3 work_to_scrgb(vec3 e, int xfer) {
    if (xfer == 1) return pq_to_scrgb(e);
    vec3 y = vec3(knee_dec(e.x), knee_dec(e.y), knee_dec(e.z)) * PW;
    return xfer == 3 ? TO709 * y : y;
}

// HDR10 (RGB10A2 holding PQ BT.2020 codes, xfer 5): the same SDR-like space, so a PQ swapchain is worked on like an
// scRGB one (xfer 3) instead of in its PQ codes
vec3 hdr10_to_work(vec3 e) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / PQ_M2));
    vec3 y = pow(max(p - PQ_C1, 0.0) / (PQ_C2 - PQ_C3 * p), vec3(1.0 / PQ_M1)) * (10000.0 / 80.0) / PW;
    return vec3(knee_enc(y.x), knee_enc(y.y), knee_enc(y.z));
}
vec3 work_to_hdr10(vec3 e) {
    vec3 y = clamp(vec3(knee_dec(e.x), knee_dec(e.y), knee_dec(e.z)) * PW * (80.0 / 10000.0), 0.0, 1.0);
    vec3 p = pow(y, vec3(PQ_M1));
    return pow((PQ_C1 + PQ_C2 * p) / (1.0 + PQ_C3 * p), vec3(PQ_M2));
}

// the same four with another paper white `pw` (scRGB units; OfgCreateInfo.hdr_paper_white / 80). The functions above
// stay for the 200-nit default so it keeps its bits (the compiler folds the constant)
vec3 scrgb_to_work_pw(vec3 c, int xfer, float pw) {
    if (xfer == 1) return scrgb_to_pq(c);
    vec3 y = (xfer == 3 ? TO2020 * c : c) / pw;
    return vec3(knee_enc(y.x), knee_enc(y.y), knee_enc(y.z));
}
vec3 work_to_scrgb_pw(vec3 e, int xfer, float pw) {
    if (xfer == 1) return pq_to_scrgb(e);
    vec3 y = vec3(knee_dec(e.x), knee_dec(e.y), knee_dec(e.z)) * pw;
    return xfer == 3 ? TO709 * y : y;
}
vec3 hdr10_to_work_pw(vec3 e, float pw) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / PQ_M2));
    vec3 y = pow(max(p - PQ_C1, 0.0) / (PQ_C2 - PQ_C3 * p), vec3(1.0 / PQ_M1)) * (10000.0 / 80.0) / pw;
    return vec3(knee_enc(y.x), knee_enc(y.y), knee_enc(y.z));
}
vec3 work_to_hdr10_pw(vec3 e, float pw) {
    vec3 y = clamp(vec3(knee_dec(e.x), knee_dec(e.y), knee_dec(e.z)) * pw * (80.0 / 10000.0), 0.0, 1.0);
    vec3 p = pow(y, vec3(PQ_M1));
    return pow((PQ_C1 + PQ_C2 * p) / (1.0 + PQ_C3 * p), vec3(PQ_M2));
}
