#include "SwiftPM.h"
// SPDX-License-Identifier: MIT
#include "DarwinFeatures.h"
#include <FEXCore/Utils/LogManager.h>

namespace FEX {
void FEX::CPUFeatures::FillFeatureFlags() {
#define ENABLE_FEATURE_IF(Reg, FeatureName) \
  if ((Reg).Supports##FeatureName()) {      \
    SetFeature(Feature::FeatureName);       \
  }

  // ISAR0
  ENABLE_FEATURE_IF(ISAR0, AES);
  ENABLE_FEATURE_IF(ISAR0, PMULL);
  ENABLE_FEATURE_IF(ISAR0, SHA1);
  ENABLE_FEATURE_IF(ISAR0, SHA2);
  ENABLE_FEATURE_IF(ISAR0, SHA512);
  ENABLE_FEATURE_IF(ISAR0, CRC32);
  ENABLE_FEATURE_IF(ISAR0, LSE);
  ENABLE_FEATURE_IF(ISAR0, LSE128);
  ENABLE_FEATURE_IF(ISAR0, TME);
  ENABLE_FEATURE_IF(ISAR0, RDM);
  ENABLE_FEATURE_IF(ISAR0, SHA3);
  ENABLE_FEATURE_IF(ISAR0, SM3);
  ENABLE_FEATURE_IF(ISAR0, SM4);
  ENABLE_FEATURE_IF(ISAR0, DotProd);
  ENABLE_FEATURE_IF(ISAR0, FlagM);
  ENABLE_FEATURE_IF(ISAR0, FlagM2);
  ENABLE_FEATURE_IF(ISAR0, RNDR);

  // ISAR1
  ENABLE_FEATURE_IF(ISAR1, DPB);
  ENABLE_FEATURE_IF(ISAR1, DPB2);
  ENABLE_FEATURE_IF(ISAR1, JSCVT);
  ENABLE_FEATURE_IF(ISAR1, FCMA);
  ENABLE_FEATURE_IF(ISAR1, LRCPC);
  ENABLE_FEATURE_IF(ISAR1, LRCPC2);
  ENABLE_FEATURE_IF(ISAR1, LRCPC3);
  ENABLE_FEATURE_IF(ISAR1, FRINTTS);
  ENABLE_FEATURE_IF(ISAR1, SB);
  ENABLE_FEATURE_IF(ISAR1, SPECRES);
  ENABLE_FEATURE_IF(ISAR1, SPECRES2);
  ENABLE_FEATURE_IF(ISAR1, BF16);
  ENABLE_FEATURE_IF(ISAR1, SME_F64F64);
  ENABLE_FEATURE_IF(ISAR1, I8MM);
  ENABLE_FEATURE_IF(ISAR1, XS);
  ENABLE_FEATURE_IF(ISAR1, LS64);
  ENABLE_FEATURE_IF(ISAR1, LS64_V);
  ENABLE_FEATURE_IF(ISAR1, LS64_ACCDATA);

  // ISAR2
  ENABLE_FEATURE_IF(ISAR2, WFxt);
  ENABLE_FEATURE_IF(ISAR2, RPRES);
  ENABLE_FEATURE_IF(ISAR2, PACQARMA3);
  ENABLE_FEATURE_IF(ISAR2, MOPS);
  ENABLE_FEATURE_IF(ISAR2, HBC);
  ENABLE_FEATURE_IF(ISAR2, CLRBHB);
  ENABLE_FEATURE_IF(ISAR2, SYSREG128);
  ENABLE_FEATURE_IF(ISAR2, SYSINSTR128);
  ENABLE_FEATURE_IF(ISAR2, PRFMSLC);
  ENABLE_FEATURE_IF(ISAR2, RPRFM);
  ENABLE_FEATURE_IF(ISAR2, CSSC);

  // PFR0
  ENABLE_FEATURE_IF(PFR0, FP);
  if (PFR0.SupportsHP()) {
    SetFeature(Feature::FP16);
  }
  if (PFR0.SupportsAdvSIMD()) {
    SetFeature(Feature::ASIMD);
  }
  if (PFR0.SupportsASIMDHP()) {
    SetFeature(Feature::ASIMD16);
  }
  ENABLE_FEATURE_IF(PFR0, RAS);
  ENABLE_FEATURE_IF(PFR0, SVE);
  ENABLE_FEATURE_IF(PFR0, DIT);
  ENABLE_FEATURE_IF(PFR0, CSV2);
  ENABLE_FEATURE_IF(PFR0, CSV3);

  // PFR1
  ENABLE_FEATURE_IF(PFR1, BTI);
  ENABLE_FEATURE_IF(PFR1, SSBS);
  ENABLE_FEATURE_IF(PFR1, SSBS2);
  ENABLE_FEATURE_IF(PFR1, MTE);
  ENABLE_FEATURE_IF(PFR1, MTE2);
  ENABLE_FEATURE_IF(PFR1, MTE3);
  ENABLE_FEATURE_IF(PFR1, SME);
  ENABLE_FEATURE_IF(PFR1, SME2);

  // MMFR0
  ENABLE_FEATURE_IF(MMFR0, ECV);

  // MMFR1
  ENABLE_FEATURE_IF(MMFR1, AFP);

  // MMFR2
  ENABLE_FEATURE_IF(MMFR2, LSE2);

  // ZFR0
  if (Supports(Feature::SVE)) {
    ENABLE_FEATURE_IF(ZFR0, SVE2);
    ENABLE_FEATURE_IF(ZFR0, SVE2_1);
    ENABLE_FEATURE_IF(ZFR0, SVE_AES);
    ENABLE_FEATURE_IF(ZFR0, SVE_PMULL128);
    ENABLE_FEATURE_IF(ZFR0, SVE_BitPerm);
    ENABLE_FEATURE_IF(ZFR0, SVE_BF16);
    ENABLE_FEATURE_IF(ZFR0, SVE_B16B16);
    ENABLE_FEATURE_IF(ZFR0, SVE_SHA3);
    ENABLE_FEATURE_IF(ZFR0, SVE_SM4);
    ENABLE_FEATURE_IF(ZFR0, SVE_I8MM);
    ENABLE_FEATURE_IF(ZFR0, SVE_F32MM);
    ENABLE_FEATURE_IF(ZFR0, SVE_F64MM);
  }

#undef ENABLE_FEATURE_IF
}

void FetchHostFeatures(FEX::CPUFeatures& Features, FEXCore::HostFeatures& HostFeatures, bool SupportsCacheMaintenanceOps, uint64_t CTR,
                       uint64_t MIDR) {
  HostFeatures.SupportsCacheMaintenanceOps = SupportsCacheMaintenanceOps;

  HostFeatures.SupportsAES = Features.Supports(CPUFeatures::Feature::AES);
  HostFeatures.SupportsCRC = Features.Supports(CPUFeatures::Feature::CRC32);
  HostFeatures.SupportsSHA = Features.Supports(CPUFeatures::Feature::SHA1) && Features.Supports(CPUFeatures::Feature::SHA2);
  HostFeatures.SupportsAtomics = Features.Supports(CPUFeatures::Feature::LSE);
  HostFeatures.SupportsRAND = Features.Supports(CPUFeatures::Feature::RNDR);

  // Only supported when FEAT_AFP is supported
  HostFeatures.SupportsAFP = Features.Supports(CPUFeatures::Feature::AFP);
  HostFeatures.SupportsRCPC = Features.Supports(CPUFeatures::Feature::LRCPC);
  HostFeatures.SupportsTSOImm9 = Features.Supports(CPUFeatures::Feature::LRCPC2);
  HostFeatures.SupportsPMULL_128Bit = Features.Supports(CPUFeatures::Feature::PMULL);
  HostFeatures.SupportsCSSC = Features.Supports(CPUFeatures::Feature::CSSC);
  HostFeatures.SupportsFCMA = Features.Supports(CPUFeatures::Feature::FCMA);
  HostFeatures.SupportsFlagM = Features.Supports(CPUFeatures::Feature::FlagM);
  HostFeatures.SupportsFlagM2 = Features.Supports(CPUFeatures::Feature::FlagM2);
  HostFeatures.SupportsFRINTTS = Features.Supports(CPUFeatures::Feature::FRINTTS);
  HostFeatures.SupportsRPRES = Features.Supports(CPUFeatures::Feature::RPRES);
  HostFeatures.SupportsSVEBitPerm = Features.Supports(CPUFeatures::Feature::SVE_BitPerm);
  HostFeatures.SupportsECV = Features.Supports(CPUFeatures::Feature::ECV);
  HostFeatures.SupportsWFXT = Features.Supports(CPUFeatures::Feature::WFxt);
  HostFeatures.SupportsI8MM = Features.Supports(CPUFeatures::Feature::I8MM);
  HostFeatures.SupportsDotProd = Features.Supports(CPUFeatures::Feature::DotProd);
  HostFeatures.SupportsBF16 = Features.Supports(CPUFeatures::Feature::BF16);
  HostFeatures.SupportsSVE2_1 = Features.Supports(CPUFeatures::Feature::SVE2_1);

  HostFeatures.ProcessFeatures.SupportsSVE128 = Features.Supports(CPUFeatures::Feature::SVE2);
  HostFeatures.ProcessFeatures.SupportsSVE256 = Features.Supports(CPUFeatures::Feature::SVE2) && Features.GetSVEVectorLengthInBits() >= 256;
  HostFeatures.SupportsMOPS = Features.Supports(CPUFeatures::Feature::MOPS);

  // Check if we can support cacheline clears
  if (Features.GetDCZID().SupportsDCZVA()) {
    // If the DC ZVA size matches the emulated cache line size
    // This means we can use the instruction
    constexpr static uint64_t CACHELINE_SIZE = 64;
    HostFeatures.SupportsCLZERO = Features.GetDCZID().BlockSizeInBytes() == CACHELINE_SIZE;
  }

  HostFeatures.Supports3DNow = true;
  HostFeatures.SupportsAVXInst = true;
  HostFeatures.SupportsAES256 = HostFeatures.SupportsAVX() && HostFeatures.SupportsAES;
  HostFeatures.SupportsPreserveAllABI = __has_attribute(preserve_all);
  HostFeatures.PreferZVAForVZero = false;

  if (CTR) {
    HostFeatures.DCacheLineLog2 = (CTR >> 16) & 0xF;
  } else {
    // 64-bytes
    HostFeatures.DCacheLineLog2 = 4;
  }

  if (!HostFeatures.SupportsAtomics) {
    WARN_ONCE_FMT("Host CPU doesn't support atomics. Expect bad performance");
  }
}
} // namespace FEX
