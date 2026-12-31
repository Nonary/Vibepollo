#pragma once

// Private, versioned ABI between the session worker and its package-owned
// observer. Qt and libKScreen are loaded only after broker authentication.
struct kwin_output_identity_v1 {
  void *context;
  int (*poll)(void *context);  // positive when verified, zero pending, negative on loss
  void (*destroy)(void *context);
};

extern "C" bool vibepollo_kwin_output_identity_v1(const char *name, kwin_output_identity_v1 *result);
