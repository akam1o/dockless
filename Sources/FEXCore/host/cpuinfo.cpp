// /proc/cpuinfo describes the same CPUID leaves the guest observes.
#include "FEXHost.h"
#include <FEXCore/Core/Context.h>

extern "C" char dkl_x86_cpuinfo[4096];
struct Flag {
  uint32_t leaf;
  char reg;  // 'c', 'd', 'b' (CPUID's ecx, edx, ebx)
  int bit;
  const char* name;
};
constexpr Flag FLAGS[] = {
  {1, 'd', 0, "fpu"},       {1, 'd', 1, "vme"},          {1, 'd', 2, "de"},          {1, 'd', 3, "pse"},          {1, 'd', 4, "tsc"},
  {1, 'd', 5, "msr"},       {1, 'd', 6, "pae"},          {1, 'd', 7, "mce"},         {1, 'd', 8, "cx8"},          {1, 'd', 9, "apic"},
  {1, 'd', 11, "sep"},      {1, 'd', 12, "mtrr"},        {1, 'd', 13, "pge"},        {1, 'd', 14, "mca"},         {1, 'd', 15, "cmov"},
  {1, 'd', 16, "pat"},      {1, 'd', 17, "pse36"},       {1, 'd', 19, "clflush"},    {1, 'd', 23, "mmx"},         {1, 'd', 24, "fxsr"},
  {1, 'd', 25, "sse"},      {1, 'd', 26, "sse2"},        {1, 'd', 28, "ht"},         {0x80000001, 'd', 11, "syscall"},
  {0x80000001, 'd', 20, "nx"}, {0x80000001, 'd', 26, "pdpe1gb"}, {0x80000001, 'd', 27, "rdtscp"}, {0x80000001, 'd', 29, "lm"},
  {1, 'c', 0, "pni"},       {1, 'c', 1, "pclmulqdq"},    {1, 'c', 3, "monitor"},     {1, 'c', 9, "ssse3"},        {1, 'c', 12, "fma"},
  {1, 'c', 13, "cx16"},     {1, 'c', 19, "sse4_1"},      {1, 'c', 20, "sse4_2"},     {1, 'c', 22, "movbe"},       {1, 'c', 23, "popcnt"},
  {1, 'c', 25, "aes"},      {1, 'c', 26, "xsave"},       {1, 'c', 28, "avx"},        {1, 'c', 29, "f16c"},        {1, 'c', 30, "rdrand"},
  {1, 'c', 31, "hypervisor"}, {0x80000001, 'c', 0, "lahf_lm"}, {0x80000001, 'c', 5, "abm"}, {0x80000001, 'c', 6, "sse4a"},
  {0x80000001, 'c', 8, "3dnowprefetch"}, {7, 'b', 0, "fsgsbase"}, {7, 'b', 3, "bmi1"}, {7, 'b', 5, "avx2"}, {7, 'b', 8, "bmi2"},
  {7, 'b', 9, "erms"},      {7, 'b', 18, "rdseed"},      {7, 'b', 19, "adx"},        {7, 'b', 23, "clflushopt"},  {7, 'b', 24, "clwb"},
  {7, 'b', 29, "sha_ni"},   {7, 'c', 9, "vaes"},         {7, 'c', 10, "vpclmulqdq"}, {7, 'c', 22, "rdpid"},       {7, 'd', 4, "fsrm"},
};
void tell_cpuinfo(Context *ctx) {
  auto id = [ctx](uint32_t f, uint32_t l = 0) { return ctx->RunCPUIDFunction(f, l); };
  auto r0 = id(0), r1 = id(1);
  char vendor[13] = {0}, model[49] = {0};
  memcpy(vendor, &r0.ebx, 4);
  memcpy(vendor + 4, &r0.edx, 4);
  memcpy(vendor + 8, &r0.ecx, 4);
  if (id(0x80000000).eax >= 0x80000004) {
    for (uint32_t k = 0; k < 3; k++) {
      auto r = id(0x80000002 + k);
      memcpy(model + 16 * k, &r, 16);
    }
  }
  const char* name = model;
  while (*name == ' ') name++;
  uint32_t family = (r1.eax >> 8) & 0xf, mdl = (r1.eax >> 4) & 0xf, stepping = r1.eax & 0xf;
  if (family == 0xf) family += (r1.eax >> 20) & 0xff;
  if (family >= 6) mdl |= ((r1.eax >> 16) & 0xf) << 4;
  char flags[1024] = "";
  for (const auto& f : FLAGS) {
    if (f.leaf == 7 && r0.eax < 7) continue;
    auto r = id(f.leaf, 0);
    uint32_t v = f.reg == 'c' ? r.ecx : f.reg == 'd' ? r.edx : r.ebx;
    if (v >> f.bit & 1) {
      if (flags[0]) strlcat(flags, " ", sizeof flags);
      strlcat(flags, f.name, sizeof flags);
    }
  }
  char text[2048];
  int n = snprintf(text, sizeof text,
                   "vendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\nstepping\t: %u\ncpu MHz\t\t: 3000.000\n"
                   "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: %u\nwp\t\t: yes\nflags\t\t: %s\nbogomips\t: 6000.00\n"
                   "clflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: 48 bits physical, 48 bits virtual\npower management:\n",
                   vendor, family, mdl, name, stepping, r0.eax, flags);
  if (n > 0) strlcpy(dkl_x86_cpuinfo, text, 4096);
}
