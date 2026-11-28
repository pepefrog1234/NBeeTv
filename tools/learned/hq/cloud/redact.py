"""Exclude provider URLs, account credentials and auth diagnostics from local CLI logs."""
import re
import sys

for line in sys.stdin:
    line = re.sub(r'https?://[^\s<>"]+', '[URL]', line)
    line = re.sub(r'(?i)\b(bearer\s+|ya29\.|eyJ)[a-z0-9_.~+/=-]+', '[credential]', line)
    if re.search(r'(?i)(?:access[_ -]?token|refresh[_ -]?token|authorization|x-goog-signature|client_secret|runtime_proxy_token|api[_ -]?key)', line):
        line = "[colab] 已略去授權診斷細節\n"
    print(line, end="", flush=True)
