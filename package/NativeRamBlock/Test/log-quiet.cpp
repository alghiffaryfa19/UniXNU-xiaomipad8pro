// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../VolatileLog.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

using Lines = std::vector<std::string>;
static std::string line;
static void capture(const char *format, ...) {
  char buf[512];
  va_list args;
  va_start(args,format);
  const int n=vsnprintf(buf,sizeof buf,format,args);
  va_end(args);
  assert(n>0 && size_t(n)<sizeof buf);
  line=buf;
}

static Lines replay(bool verbose) {
  VolatilePool pool;
  Lines output;
  uint64_t last=0, shown=0, refusals=0;
  struct Sample { unsigned ms, pages, noSpace, noMemory; };
  for (const auto &s : {Sample{1,256,0,0}, {10000,512,0,0}, {10001,512,0,0}, {10100,512,1,0},
                        {10101,512,1,1}, {11001,512,1,1}, {12000,512,1,1}, {22000,768,1,1}}) {
    pool.refusedNoSpace=s.noSpace; pool.refusedNoMemory=s.noMemory;
    const bool moved=s.pages!=shown, refused=s.noSpace+s.noMemory!=refusals;
    const uint64_t since=(s.ms-last)*1000000;
    if (volatileLogDue(verbose,last==0,since,moved,refused)) {
      VolatileStatus sample(uint64_t(s.pages)*4096,pool);
      sample.print(capture);
      output.push_back(line);
    }
    if ((!verbose && refused) || volatileLogDue(true,last==0,since,moved,refused)) {
      last=s.ms; shown=s.pages; refusals=s.noSpace+s.noMemory;
    }
  }
  return output;
}

int main() {
  const Lines loud=replay(true), quiet=replay(false);
  assert(loud.size()==4 && quiet.size()==2);
  const std::string first="NativeRamBlock: volatile: 256 pages, 1 MiB resident (0 MiB held in chunks, peak 0 MiB, budget 0 MiB); 0 pages unmapped; writes refused: 0 no space, 0 no memory; 0 waits, 0 chunk failures; 0 MiB ready (reserve 64 MiB), 0 fallback chunks, 0 rounds with nothing to be had\n";
  assert(loud[0]==first);
  const std::string ordinary="NativeRamBlock: volatile: 512 pages, 2 MiB resident"+first.substr(first.find(" (0 MiB"));
  assert(loud[1]==ordinary);
  auto expected=ordinary;
  expected.replace(expected.find("0 no space"),1,"1");
  assert(quiet[0]==expected);
  expected.replace(expected.find("0 no memory"),1,"1");
  assert(quiet[1]==expected && loud[2]==expected);
  expected.replace(expected.find("512 pages, 2"),12,"768 pages, 3");
  assert(loud[3]==expected);
  puts("PASS RAM: 4 original records, 2 quiet; independent no-space/no-memory increments preserved");
}
