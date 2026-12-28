/* SPDX-License-Identifier: EUPL-1.2 */
/* check.h: counting checks of the tests of DLLs */
#include <stdio.h>
#include <string.h>
static volatile LONG bad, done;
#define IS(ok) do { DWORD e_; InterlockedIncrement(&done); if (!(ok)) { e_ = GetLastError(); InterlockedIncrement(&bad); printf("%s:%d: %s (error %lu)\n", __FILE__, __LINE__, #ok, e_); } } while (0)
/* fails, and with this error */
#define NOT(call, err) do { InterlockedIncrement(&done); SetLastError(0xdead); int r_ = !!(call); DWORD e_ = GetLastError(); \
	if (r_ || e_ != (DWORD)(err)) { InterlockedIncrement(&bad); printf("%s:%d: %s: %s with %lu, not %lu\n", __FILE__, __LINE__, #call, r_ ? "worked" : "failed", e_, (DWORD)(err)); } } while (0)
#define END(name) (printf(name ": %d checks, %d wrong\n", (int)done, (int)bad), bad != 0)
