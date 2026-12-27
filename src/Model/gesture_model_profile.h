#pragma once
// Bootstrap builds preserve the bundled model and its original preprocessing.
// Personal-model builds generate this header together with the matching model.
#define GESTURE_MODEL_PREPROCESS_VERSION 1
#define GESTURE_MODEL_PREPROCESS_NAME "legacy100-v1"
#define GESTURE_MODEL_PREPROCESS_HASH "legacy100-v1"

// Deployment snapshots fill exact identities. An unlabelled manual build must
// remain unknown to the desktop updater instead of claiming a personal model.
#ifndef GESTURE_MODEL_SHA256
#define GESTURE_MODEL_SHA256 ""
#endif
#ifndef GESTURE_MODEL_BUNDLE_SHA256
#define GESTURE_MODEL_BUNDLE_SHA256 ""
#endif
#ifndef GESTURE_MODEL_KIND
#define GESTURE_MODEL_KIND "builtin"
#endif
