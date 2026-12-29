# VYTOC defaults to vytoc on PATH, then ../../voltlang/vytoc.
test:
	sh tests/run.sh

# test, plus the conformance run and the API probe built for windows-x64 and
# run under Wine (needs wine and x86_64-w64-mingw32-gcc).
test-wine:
	WINE=1 sh tests/run.sh

verify:
	sh html/native/refresh-lexbor.sh --verify
	sh tests/html5lib/fetch.sh --verify

.PHONY: test test-wine verify
