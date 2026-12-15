"""Select the register decoder and feature mapping from the pinned FEX source."""
from pathlib import Path
import sys

source, dest = map(Path, sys.argv[1:])
header = (source / "HostFeatures.h").read_text()
cpp = (source / "HostFeatures.cpp").read_text()


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


# The original accessor reads CTR_EL0 in the caller. Darwin can trap that
# read, and the JIT runs in a different address space on an HVF vCPU.
header = (header[:header.index("GetCPUIDFeatureRegisters()")] +
          "GetCPUIDFeatureRegisters(uint64_t CTR) const {\n" +
          header[header.index("    return {", header.index("GetCPUIDFeatureRegisters()")):])
header = (header[:header.index("void FillMIDRInformationViaLinux")] +
          section(header, "void FetchHostFeatures(", "FEXCore::HostFeatures FetchHostFeatures(") +
          "} // namespace FEX\n")

# Omit Linux probes, simulator paths, FPCR writes in the host process and
# command-line overrides. HVF supplies no MIDR for the per-core workarounds.
body = """// SPDX-License-Identifier: MIT
#include "DarwinFeatures.h"
#include <FEXCore/Utils/LogManager.h>

namespace FEX {
"""
body += section(cpp, "void FEX::CPUFeatures::FillFeatureFlags()", "#ifdef ARCHITECTURE_arm64\nstatic uint32_t GetFPCR")
body += section(cpp, "void FetchHostFeatures(", "  FEX_CONFIG_OPT(ForceSVEWidth")
body += section(cpp, "  HostFeatures.SupportsCacheMaintenanceOps =", "#ifdef VIXL_SIMULATOR\n  // Hardcode")
body += section(cpp, "  HostFeatures.ProcessFeatures.SupportsSVE128 = Features.", "\n#endif\n\n  HostFeatures.Supports3DNow")
body += section(cpp, "\n\n  HostFeatures.Supports3DNow", "#ifdef ARCHITECTURE_arm64\n  // Test if this CPU")
body = body.replace("FEX_HAS_PRESERVE_ALL_ATTR", "__has_attribute(preserve_all)")
body = body.rstrip() + "\n}\n} // namespace FEX\n"
for ext, text in (("h", header), ("cpp", body)):
    (dest / ("DarwinFeatures." + ext)).write_text("".join(line.rstrip() + "\n" for line in text.splitlines()))
