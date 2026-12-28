// Orthographic rays use t = nearT - (i + phase) * stepSize.
// Cancel the fractional entry depth, then wrap the per-pixel offset
// into the first interval. No samples are moved outside the clipped ray.
float cameraPhase(float nearT, float stepSize, float noise01) {
    return frac(nearT / max(stepSize, 1e-6) + noise01);
}
