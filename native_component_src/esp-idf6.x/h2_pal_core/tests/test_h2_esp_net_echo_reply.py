"""Execute the production ESP ICMP Echo reply matcher on crafted raw packets."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[4]

PRELUDE = r'''
#include "net/h2_pal_net.h"
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
'''

CASES = r'''
int main(void) {
  const uint8_t request[8] = {8, 0, 0, 0, 4, 5, 6, 7};
  const h2_pal_net_addr_t v4 = {.family = H2_PAL_NET_FAMILY_IPV4, .ip = {1, 2, 3, 4}};
  uint8_t v4_reply[28] = {[0] = 0x45, [3] = 28, [24] = 4, [25] = 5, [26] = 6, [27] = 7};
  assert(esp_net_echo_reply(v4_reply, sizeof(v4_reply), &v4, &v4, request));
  assert(!esp_net_echo_reply(v4_reply, sizeof(v4_reply) - 1, &v4, &v4, request));
  v4_reply[20] = 8;  // An Echo Request is not a reply.
  assert(!esp_net_echo_reply(v4_reply, sizeof(v4_reply), &v4, &v4, request));
  const h2_pal_net_addr_t v6 = {.family = H2_PAL_NET_FAMILY_IPV6, .ip = {0x24, 0x01}};
  uint8_t v6_reply[48] = {[0] = 0x60, [5] = 8, [40] = 129, [44] = 4, [45] = 5, [46] = 6, [47] = 7};
  assert(esp_net_echo_reply(v6_reply, sizeof(v6_reply), &v6, &v6, request));
  assert(!esp_net_echo_reply(v6_reply, sizeof(v6_reply), &v6, &v4, request));
  v6_reply[47] = 8;  // The identifier and sequence must match the request.
  assert(!esp_net_echo_reply(v6_reply, sizeof(v6_reply), &v6, &v6, request));
  puts("ESP Echo reply: IPv4/IPv6 match, truncation, type, source and identifier cases PASS");
  return 0;
}
'''


class ESPEchoReply(unittest.TestCase):
    def test_production_matcher_accepts_only_the_requested_reply(self):
        source = (ROOT / "native_component_src/esp-idf6.x/h2_pal_core/src/h2_esp_platform_net.c").read_text()
        start = source.index("static bool esp_net_echo_reply(")
        end = source.index("static uint64_t esp_net_monotonic_ms(", start)
        compiler = shutil.which("cc")
        self.assertTrue(compiler, "a native C compiler is required")
        with tempfile.TemporaryDirectory(prefix="h2-esp-echo-reply-") as temporary:
            test = Path(temporary) / "echo.c"
            binary = Path(temporary) / "echo"
            test.write_text(PRELUDE + source[start:end] + CASES)
            build = subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                    "-I" + str(ROOT / "pal/include"), str(test), "-o", str(binary)],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
