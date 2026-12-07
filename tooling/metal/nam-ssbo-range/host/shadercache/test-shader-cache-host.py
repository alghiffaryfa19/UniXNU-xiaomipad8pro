# SPDX-License-Identifier: GPL-2.0-or-later
"""Host checks of NativeBridgeMetalFrontend.mm's compiler-reply cache.

The test compiles the production cache functions (the block between NBShaderCacheHeader and the compiler-version
comment) into a small executable. Only confstr and NSSearchPathForDirectoriesInDomains are replaced, to keep every
write in a temporary directory. sandbox-exec supplies real write denials; no tablet or built Metal bridge is needed.

Checked:
  * the per-owner com.apple.metal directory is first, the two legacy directories keep their order, and the Apple
    libraries<decimal>.data name contains exactly the same 256-bit key as the legacy SHA256.reply name;
  * a denied first directory falls through to $DARWIN_USER_CACHE_DIR/native-metal-shaders, and denying both user
    cache directories still leaves ~/Library/Caches/native-metal-shaders readable and writable;
  * concurrent writers of one key use <name>.data.tmp plus rename: the destination remains a complete valid reply,
    no temporary file survives, and the cache reads back the winner's payload and warnings.
"""

import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[5]
FRONTEND = ROOT / "tooling/metal/nam-ssbo-range/source/work/adapter/NativeBridgeMetalFrontend.mm"
OWNER = "shader-cache-host"
REQUEST = bytes(range(18))
KEY = hashlib.sha256(bytes(range(16)) + struct.pack("<I", 13) + REQUEST).hexdigest()
REPLY_NAME = KEY + ".reply"
METAL_NAME = "libraries" + str(int(KEY, 16)) + ".data"

PREFIX = r'''#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static size_t testConfstr(int name, char *buffer, size_t size) {
 const char *cache=getenv("NAM_SHADER_CACHE_TEST_CACHE");
 if(name!=_CS_DARWIN_USER_CACHE_DIR || !cache || !*cache)return 0;
 return strlcpy(buffer,cache,size)+1;
}
static NSArray<NSString *> *testSearchPath(NSSearchPathDirectory directory,NSSearchPathDomainMask domain,BOOL expand) {
 (void)directory;(void)domain;(void)expand;
 const char *legacy=getenv("NAM_SHADER_CACHE_TEST_LEGACY");
 return legacy && *legacy ? @[@(legacy)] : @[];
}
#define confstr testConfstr
#define NSSearchPathForDirectoriesInDomains testSearchPath
'''

SUFFIX = r'''
#undef confstr
#undef NSSearchPathForDirectoriesInDomains

static NSString *requestName(void) {
 unsigned char uuid[16];
 for(unsigned i=0;i<16;i++)uuid[i]=(unsigned char)i;
 std::vector<uint8_t> request={0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17};
 return shaderCachePath(uuid,13,request);
}
int main(int argc,char **argv) {
 @autoreleasepool {
  if(argc<2)return 2;
  NSString *name=requestName();
  if(!strcmp(argv[1],"paths")) {
   NSString *metal=nil;
   for(NSString *directory in shaderCacheDirectories(&metal))printf("DIR=%s\n",directory.UTF8String);
   printf("METAL_DIR=%s\n",metal.UTF8String);
   printf("NAME=%s\n",name.UTF8String);
   printf("METAL_NAME=%s\n",shaderCacheFilename(name,true).UTF8String);
   return name?0:1;
  }
  if(argc!=3 || !name)return 2;
  NSData *wanted=[@(argv[2]) dataUsingEncoding:NSUTF8StringEncoding];
  NSString *expectedWarnings=[NSString stringWithFormat:@"warning %s",argv[2]];
  if(!strcmp(argv[1],"write")) {
   shaderCacheWrite(name,wanted,expectedWarnings);
   return 0;
  }
  if(!strcmp(argv[1],"read")) {
   NSData *metallib=nil;NSString *warnings=nil;
   if(!shaderCacheRead(name,&metallib,&warnings) || ![metallib isEqualToData:wanted] ||
      ![warnings isEqualToString:expectedWarnings]) {
    fprintf(stderr,"cache reply mismatch\n");
    return 1;
   }
   printf("READ=%s\n",argv[2]);
   return 0;
  }
  return 2;
 }
}
'''


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, timeout=60, **kwargs)
    if result.returncode:
        raise RuntimeError(
            f"command failed ({result.returncode}): {command!r}\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    return result


def profile(path, denied):
    rules = "\n".join(f"(deny file-write* (subpath {str(directory)!r}))" for directory in denied)
    # SBPL strings use double quotes; Python paths in this test contain no quotes or backslashes.
    rules = rules.replace("'", '"')
    path.write_text(f"(version 1)\n(allow default)\n{rules}\n")
    return path


def main():
    source = FRONTEND.read_text()
    start = source.index("struct NBShaderCacheHeader")
    end = source.index("// For refusal texts:", start)
    cache_source = source[start:end]
    for function in ("shaderCachePath", "shaderCacheWrite", "shaderCacheRead", "shaderCacheOpenMetalTemporary"):
        if function not in cache_source:
            raise AssertionError(f"production cache block does not contain {function}")

    with tempfile.TemporaryDirectory(prefix="nam-shader-cache-") as temporary:
        work = Path(temporary).resolve()  # Sandbox paths must not use /var's symlink to /private/var.
        generated = work / "shader_cache_host.mm"
        executable = work / OWNER
        generated.write_text(PREFIX + cache_source + SUFFIX)
        run([
            "xcrun", "clang++", "-fobjc-arc", "-O1", "-std=c++17", "-Wall", "-Wextra", "-Werror",
            "-x", "objective-c++", str(generated), "-o", str(executable), "-framework", "Foundation",
        ])

        def environment(cache, legacy):
            env = os.environ.copy()
            env["NAM_SHADER_CACHE_TEST_CACHE"] = str(cache) + "/"
            env["NAM_SHADER_CACHE_TEST_LEGACY"] = str(legacy)
            env.pop("NATIVE_METAL_NO_SHADER_CACHE", None)
            return env

        cache = work / "user-cache"
        legacy = work / "Library-Caches"
        env = environment(cache, legacy)
        listing = run([str(executable), "paths"], env=env).stdout.splitlines()
        values = dict(line.split("=", 1) for line in listing)
        metal = cache / OWNER / "com.apple.metal" / OWNER
        user = cache / "native-metal-shaders"
        old = legacy / "native-metal-shaders"
        assert [line[4:] for line in listing if line.startswith("DIR=")] == [str(metal), str(user), str(old)]
        assert values["METAL_DIR"] == str(metal)
        assert values["NAME"] == REPLY_NAME
        assert values["METAL_NAME"] == METAL_NAME
        assert re.fullmatch(r"libraries[0-9]+\.data", METAL_NAME)
        assert int(METAL_NAME[len("libraries"):-len(".data")]) == int(KEY, 16)
        print("PASS path order, per-owner Metal directory, and lossless decimal key")

        denied_first = profile(work / "deny-first.sb", [metal])
        boxed = ["sandbox-exec", "-f", str(denied_first), str(executable)]
        run(boxed + ["write", "fallback"], env=env)
        assert (user / REPLY_NAME).is_file(), f"fallback reply missing; files: {[str(path) for path in work.rglob('*')]}"
        assert not (metal / METAL_NAME).exists()
        assert run(boxed + ["read", "fallback"], env=env).stdout.strip() == "READ=fallback"
        assert not list(cache.rglob("*.tmp"))
        print("PASS denied first directory falls back to the user reply cache")

        legacy_cache = work / "legacy-user-cache"
        legacy_env = environment(legacy_cache, legacy)
        legacy_metal = legacy_cache / OWNER / "com.apple.metal" / OWNER
        legacy_user = legacy_cache / "native-metal-shaders"
        denied_two = profile(work / "deny-two.sb", [legacy_metal, legacy_user])
        legacy_boxed = ["sandbox-exec", "-f", str(denied_two), str(executable)]
        run(legacy_boxed + ["write", "legacy"], env=legacy_env)
        assert (old / REPLY_NAME).is_file()
        assert run(legacy_boxed + ["read", "legacy"], env=legacy_env).stdout.strip() == "READ=legacy"
        print("PASS legacy Library/Caches reply write and ordered fallback read")

        atomic_cache = work / "atomic-user-cache"
        atomic_env = environment(atomic_cache, work / "atomic-Library-Caches")
        atomic_metal = atomic_cache / OWNER / "com.apple.metal" / OWNER
        destination = atomic_metal / METAL_NAME
        run([str(executable), "write", "old"], env=atomic_env)
        assert run([str(executable), "read", "old"], env=atomic_env).stdout.strip() == "READ=old"
        destination.with_name(destination.name + ".tmp").write_bytes(b"stale partial reply")
        payloads = [f"payload-{index}" for index in range(6)]
        writers = [
            subprocess.Popen(
                [str(executable), "write", payload], env=atomic_env,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            for payload in payloads
        ]
        for writer in writers:
            stdout, stderr = writer.communicate(timeout=60)
            if writer.returncode:
                raise RuntimeError(f"concurrent writer failed: {stdout}\n{stderr}")
        winners = []
        for payload in payloads:
            result = subprocess.run(
                [str(executable), "read", payload], env=atomic_env,
                capture_output=True, text=True, timeout=60,
            )
            if result.returncode == 0:
                winners.append(payload)
        assert len(winners) == 1, f"expected one complete new reply, got {winners}"
        assert destination.is_file()
        assert not list(atomic_cache.rglob("*.tmp"))
        assert not list(atomic_metal.glob("*.reply"))
        print(f"PASS atomic concurrent writes read back {winners[0]} with no temporary residue")

    print("RESULT PASS")


if __name__ == "__main__":
    main()
