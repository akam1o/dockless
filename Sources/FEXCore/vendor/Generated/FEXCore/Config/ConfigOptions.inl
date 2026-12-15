#ifdef ENVLOADER
#undef ENVLOADER
if (false) {}
else if (Key == "FEX_JITFEATURES") {
	Value = FEXCore::Config::EnumParser(FEXCore::Config::JITFeatures_EnumPairs, Value_View);
}
else if (Key == "FEX_HOSTFEATURES") {
	Value = FEXCore::Config::EnumParser(FEXCore::Config::HostFeatures_EnumPairs, Value_View);
}
else if (Key == "FEX_PASSMANAGERDUMPIR") {
	Value = FEXCore::Config::EnumParser(FEXCore::Config::PassManagerDumpIR_EnumPairs, Value_View);
}
else if (Key == "FEX_DISASSEMBLE") {
	Value = FEXCore::Config::EnumParser(FEXCore::Config::Disassemble_EnumPairs, Value_View);
}
else if (Key == "FEX_SMCCHECKS") {
	Value = FEXCore::Config::Handler::SMCCheckHandler(Value_View);
}
#endif
#ifdef JSONLOADER
#undef JSONLOADER
if (false) {}
else if (KeyName == "JITFeatures") {
	Set(KeyOption, FEXCore::Config::EnumParser(FEXCore::Config::JITFeatures_EnumPairs, Value_View));
}
else if (KeyName == "HostFeatures") {
	Set(KeyOption, FEXCore::Config::EnumParser(FEXCore::Config::HostFeatures_EnumPairs, Value_View));
}
else if (KeyName == "Env") {
	AppendStrArrayValue(KeyOption, ConfigString);
}
else if (KeyName == "HostEnv") {
	AppendStrArrayValue(KeyOption, ConfigString);
}
else if (KeyName == "AdditionalArguments") {
	AppendStrArrayValue(KeyOption, ConfigString);
}
else if (KeyName == "PassManagerDumpIR") {
	Set(KeyOption, FEXCore::Config::EnumParser(FEXCore::Config::PassManagerDumpIR_EnumPairs, Value_View));
}
else if (KeyName == "Disassemble") {
	Set(KeyOption, FEXCore::Config::EnumParser(FEXCore::Config::Disassemble_EnumPairs, Value_View));
}
else {
	Set(KeyOption, ConfigString);
}
#endif
#ifdef ENUMDEFINES
#undef ENUMDEFINES
enum class JITFeatures : uint64_t {
	OFF = 0,
	ENABLEX87FIP = 1ULL << 0,
};
FEX_DEF_NUM_OPS(JITFeatures)
enum class HostFeatures : uint64_t {
	OFF = 0,
	ENABLESVE = 1ULL << 0,
	DISABLESVE = 1ULL << 1,
	ENABLESVE2P1 = 1ULL << 2,
	DISABLESVE2P1 = 1ULL << 3,
	ENABLEAVX = 1ULL << 4,
	DISABLEAVX = 1ULL << 5,
	ENABLEAFP = 1ULL << 6,
	DISABLEAFP = 1ULL << 7,
	ENABLELRCPC = 1ULL << 8,
	DISABLELRCPC = 1ULL << 9,
	ENABLELRCPC2 = 1ULL << 10,
	DISABLELRCPC2 = 1ULL << 11,
	ENABLECSSC = 1ULL << 12,
	DISABLECSSC = 1ULL << 13,
	ENABLEPMULL128 = 1ULL << 14,
	DISABLEPMULL128 = 1ULL << 15,
	ENABLERNG = 1ULL << 16,
	DISABLERNG = 1ULL << 17,
	ENABLECLZERO = 1ULL << 18,
	DISABLECLZERO = 1ULL << 19,
	ENABLEATOMICS = 1ULL << 20,
	DISABLEATOMICS = 1ULL << 21,
	ENABLEFCMA = 1ULL << 22,
	DISABLEFCMA = 1ULL << 23,
	ENABLEFLAGM = 1ULL << 24,
	DISABLEFLAGM = 1ULL << 25,
	ENABLEFLAGM2 = 1ULL << 26,
	DISABLEFLAGM2 = 1ULL << 27,
	ENABLEFRINTTS = 1ULL << 28,
	DISABLEFRINTTS = 1ULL << 29,
	ENABLECRYPTO = 1ULL << 30,
	DISABLECRYPTO = 1ULL << 31,
	ENABLERPRES = 1ULL << 32,
	DISABLERPRES = 1ULL << 33,
	ENABLESVEBITPERM = 1ULL << 34,
	DISABLESVEBITPERM = 1ULL << 35,
	ENABLEPRESERVEALLABI = 1ULL << 36,
	DISABLEPRESERVEALLABI = 1ULL << 37,
	ENABLEWFXT = 1ULL << 38,
	DISABLEWFXT = 1ULL << 39,
	ENABLE3DNOW = 1ULL << 40,
	DISABLE3DNOW = 1ULL << 41,
	ENABLESSE4A = 1ULL << 42,
	DISABLESSE4A = 1ULL << 43,
	ENABLEMOPS = 1ULL << 44,
	DISABLEMOPS = 1ULL << 45,
	ENABLEI8MM = 1ULL << 46,
	DISABLEI8MM = 1ULL << 47,
	ENABLEDOTPROD = 1ULL << 48,
	DISABLEDOTPROD = 1ULL << 49,
	ENABLEBF16 = 1ULL << 50,
	DISABLEBF16 = 1ULL << 51,
	ENABLETPIDRRO = 1ULL << 52,
	DISABLETPIDRRO = 1ULL << 53,
};
FEX_DEF_NUM_OPS(HostFeatures)
enum class PassManagerDumpIR : uint64_t {
	OFF = 0,
	BEFOREOPT = 1ULL << 0,
	AFTEROPT = 1ULL << 1,
	BEFOREPASS = 1ULL << 2,
	AFTERPASS = 1ULL << 3,
};
FEX_DEF_NUM_OPS(PassManagerDumpIR)
enum class Disassemble : uint64_t {
	OFF = 0,
	DISPATCHER = 1ULL << 0,
	BLOCKS = 1ULL << 1,
	STATS = 1ULL << 2,
};
FEX_DEF_NUM_OPS(Disassemble)
constexpr static std::array<StringEnumPairType, 2> JITFeatures_EnumPairs = {{
	{ "off", FEXCore::ToUnderlying(FEXCore::Config::JITFeatures::OFF) },
	{ "enablex87fip", FEXCore::ToUnderlying(FEXCore::Config::JITFeatures::ENABLEX87FIP) },
}};
constexpr static std::array<StringEnumPairType, 55> HostFeatures_EnumPairs = {{
	{ "off", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::OFF) },
	{ "enablesve", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLESVE) },
	{ "disablesve", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLESVE) },
	{ "enablesve2p1", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLESVE2P1) },
	{ "disablesve2p1", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLESVE2P1) },
	{ "enableavx", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEAVX) },
	{ "disableavx", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEAVX) },
	{ "enableafp", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEAFP) },
	{ "disableafp", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEAFP) },
	{ "enablelrcpc", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLELRCPC) },
	{ "disablelrcpc", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLELRCPC) },
	{ "enablelrcpc2", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLELRCPC2) },
	{ "disablelrcpc2", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLELRCPC2) },
	{ "enablecssc", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLECSSC) },
	{ "disablecssc", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLECSSC) },
	{ "enablepmull128", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEPMULL128) },
	{ "disablepmull128", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEPMULL128) },
	{ "enablerng", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLERNG) },
	{ "disablerng", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLERNG) },
	{ "enableclzero", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLECLZERO) },
	{ "disableclzero", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLECLZERO) },
	{ "enableatomics", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEATOMICS) },
	{ "disableatomics", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEATOMICS) },
	{ "enablefcma", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEFCMA) },
	{ "disablefcma", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEFCMA) },
	{ "enableflagm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEFLAGM) },
	{ "disableflagm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEFLAGM) },
	{ "enableflagm2", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEFLAGM2) },
	{ "disableflagm2", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEFLAGM2) },
	{ "enablefrintts", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEFRINTTS) },
	{ "disablefrintts", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEFRINTTS) },
	{ "enablecrypto", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLECRYPTO) },
	{ "disablecrypto", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLECRYPTO) },
	{ "enablerpres", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLERPRES) },
	{ "disablerpres", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLERPRES) },
	{ "enablesvebitperm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLESVEBITPERM) },
	{ "disablesvebitperm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLESVEBITPERM) },
	{ "enablepreserveallabi", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEPRESERVEALLABI) },
	{ "disablepreserveallabi", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEPRESERVEALLABI) },
	{ "enablewfxt", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEWFXT) },
	{ "disablewfxt", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEWFXT) },
	{ "enable3dnow", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLE3DNOW) },
	{ "disable3dnow", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLE3DNOW) },
	{ "enablesse4a", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLESSE4A) },
	{ "disablesse4a", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLESSE4A) },
	{ "enablemops", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEMOPS) },
	{ "disablemops", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEMOPS) },
	{ "enablei8mm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEI8MM) },
	{ "disablei8mm", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEI8MM) },
	{ "enabledotprod", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEDOTPROD) },
	{ "disabledotprod", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEDOTPROD) },
	{ "enablebf16", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLEBF16) },
	{ "disablebf16", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLEBF16) },
	{ "enabletpidrro", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::ENABLETPIDRRO) },
	{ "disabletpidrro", FEXCore::ToUnderlying(FEXCore::Config::HostFeatures::DISABLETPIDRRO) },
}};
constexpr static std::array<StringEnumPairType, 5> PassManagerDumpIR_EnumPairs = {{
	{ "off", FEXCore::ToUnderlying(FEXCore::Config::PassManagerDumpIR::OFF) },
	{ "beforeopt", FEXCore::ToUnderlying(FEXCore::Config::PassManagerDumpIR::BEFOREOPT) },
	{ "afteropt", FEXCore::ToUnderlying(FEXCore::Config::PassManagerDumpIR::AFTEROPT) },
	{ "beforepass", FEXCore::ToUnderlying(FEXCore::Config::PassManagerDumpIR::BEFOREPASS) },
	{ "afterpass", FEXCore::ToUnderlying(FEXCore::Config::PassManagerDumpIR::AFTERPASS) },
}};
constexpr static std::array<StringEnumPairType, 4> Disassemble_EnumPairs = {{
	{ "off", FEXCore::ToUnderlying(FEXCore::Config::Disassemble::OFF) },
	{ "dispatcher", FEXCore::ToUnderlying(FEXCore::Config::Disassemble::DISPATCHER) },
	{ "blocks", FEXCore::ToUnderlying(FEXCore::Config::Disassemble::BLOCKS) },
	{ "stats", FEXCore::ToUnderlying(FEXCore::Config::Disassemble::STATS) },
}};
#endif
#ifdef CONFIG_AFFECTSCODEGEN
#undef CONFIG_AFFECTSCODEGEN
constexpr static std::array<bool, 76> Config_AffectsCodeGen = {{
	true, // Multiblock
	true, // MaxInst
	true, // EnableCodeCachingWIP
	false, // EnableLazyCodeCachingWIP
	false, // EnableCodeCacheValidation
	true, // JITFeatures
	true, // HostFeatures
	true, // SmallTSCScale
	false, // HideHybrid
	true, // SoftwareRNG
	false, // CPUFeatureRegisters
	false, // DiskCache
	false, // DiskCacheFileMapping
	false, // DiskCacheValidation
	false, // DiskCacheRelocationFilter
	false, // DiskCacheAnonCaching
	false, // DiskCacheMemorySize
	false, // DiskCachePath
	false, // DiskCacheRODBNames
	false, // DiskCacheMaxFileSize
	false, // DiskCachePruneStaleEntries
	false, // RootFS
	false, // ThunkHostLibs
	false, // ThunkGuestLibs
	false, // ThunkConfig
	false, // Env
	false, // HostEnv
	false, // AdditionalArguments
	false, // DisableL2Cache
	false, // DynamicL1Cache
	false, // DynamicL1CacheIncreaseCountHeuristic
	false, // DynamicL1CacheDecreaseCountHeuristic
	true, // UndefinedFlagAcidTest
	true, // SingleStep
	true, // GdbServer
	false, // DumpIR
	false, // PassManagerDumpIR
	false, // DumpGPRs
	true, // O0
	false, // GlobalJITNaming
	false, // LibraryJITNaming
	false, // BlockJITNaming
	false, // GDBSymbols
	false, // InjectLibSegFault
	false, // Disassemble
	false, // X86Disassemble
	true, // ForceSVEWidth
	true, // DisableTelemetry
	false, // SilentLog
	false, // OutputLog
	false, // TelemetryDirectory
	false, // ProfileStats
	false, // EnableGpuvisProfiling
	true, // SMCChecks
	true, // TSOEnabled
	true, // VectorTSOEnabled
	true, // MemcpySetTSOEnabled
	true, // HalfBarrierTSOEnabled
	false, // StrictInProcessSplitLocks
	false, // KernelUnalignedAtomicBackpatching
	true, // VolatileMetadata
	true, // X87ReducedPrecision
	false, // StallProcess
	false, // HideHypervisorBit
	false, // StartupSleep
	false, // StartupSleepProcName
	true, // MonoHacks
	false, // ServerSocketPath
	false, // NeedsSeccomp
	true, // ExtendedVolatileMetadata
	false, // INTERPRETER_INSTALLED
	false, // APP_FILENAME
	false, // APP_CONFIG_NAME
	false, // IS64BIT_MODE
	false, // DISABLE_VIXL_INDIRECT_RUNTIME_CALLS
	true, // CONFIG_VERSION
}};
#endif
