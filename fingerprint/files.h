// SPDX-License-Identifier: Apache-2.0
#pragma once

// Keep the files of the secure world's fingerprint app in one folder. The
// other one has the factory calibration, which it may only read.
bool serveSecureFiles(const char* folder, const char* calibration);
