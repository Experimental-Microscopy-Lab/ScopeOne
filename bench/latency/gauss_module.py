# ScopeOne Python processing module: OpenCV Gaussian blur, timed per frame (blur_ms)
import time

import cv2

from scopeone.processing import Real, module


@module("test.gauss", "Gaussian Blur (OpenCV)", Real("sigma", "Sigma", 2.0, 0.1, 100.0, 0.1))
def gauss(image, sigma):
    t0 = time.perf_counter()
    out = cv2.GaussianBlur(image, (0, 0), sigma)
    return out, [{"name": "blur_ms", "value": 1000 * (time.perf_counter() - t0)}]
