//===-- LVXScheduleSMS.td - Processor resources for SMS -*- tablegen -*-===//
//
// PROTOTYPE, derived by script from the generated LVXSchedule.td: the same
// resources as processor resources, one SchedWriteRes per itinerary class,
// so that the MachinePipeliner's non-DFA ResourceManager can count them (LVX
// has no DFA, see LVXBundler.cpp). A class needing two units of a resource
// in its one cycle holds it for ReleaseAtCycles = 2, which a modulo
// reservation table charges to the same slot at II = 1. Belongs in BE/LLVM
// if it stays.
//
//===----------------------------------------------------------------------===//

let SchedModel = LVXModel in {

def LVXTinyPR : ProcResource<4>;
def LVXLitePR : ProcResource<2>;
def LVXFullPR : ProcResource<1>;
def LVXLsuPR : ProcResource<2>;
def LVXCompPR : ProcResource<1>;
def LVXBcuPR : ProcResource<2>;
def LVXExtPR : ProcResource<2>;
def LVXBrrpPR : ProcResource<2>;
def LVXAuxrPR : ProcResource<2>;
def LVXAuxwPR : ProcResource<2>;
def LVXXferPR : ProcResource<1>;
def LVXMemwPR : ProcResource<1>;
def LVXMiscPR : ProcResource<2>;
def LVXAccrPR : ProcResource<1>;

def LVXWR_ALL : SchedWriteRes<[LVXTinyPR, LVXLsuPR, LVXCompPR, LVXBcuPR, LVXExtPR, LVXMiscPR]> { let ReleaseAtCycles = [4, 2, 1, 2, 2, 2]; }
def : ItinRW<[LVXWR_ALL], [ALL]>;
def LVXWR_BCU : SchedWriteRes<[LVXBcuPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_BCU], [BCU]>;
def LVXWR_BCU_XFER : SchedWriteRes<[LVXBcuPR, LVXXferPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_BCU_XFER], [BCU_XFER]>;
def LVXWR_BCU_XFER_BRRP : SchedWriteRes<[LVXBcuPR, LVXBrrpPR, LVXXferPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_BCU_XFER_BRRP], [BCU_XFER_BRRP]>;
def LVXWR_BCU_BRRP : SchedWriteRes<[LVXBcuPR, LVXBrrpPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_BCU_BRRP], [BCU_BRRP]>;
def LVXWR_BCU_BRRP2 : SchedWriteRes<[LVXBcuPR, LVXBrrpPR]> { let ReleaseAtCycles = [1, 2]; }
def : ItinRW<[LVXWR_BCU_BRRP2], [BCU_BRRP2]>;
def LVXWR_BCU0_BRRP2 : SchedWriteRes<[LVXBcuPR, LVXBrrpPR]> { let ReleaseAtCycles = [1, 2]; }
def : ItinRW<[LVXWR_BCU0_BRRP2], [BCU0_BRRP2]>;
def LVXWR_BCU2 : SchedWriteRes<[LVXBcuPR]> { let ReleaseAtCycles = [2]; }
def : ItinRW<[LVXWR_BCU2], [BCU2]>;
def LVXWR_BCU2_X : SchedWriteRes<[LVXBcuPR]> { let ReleaseAtCycles = [2]; }
def : ItinRW<[LVXWR_BCU2_X], [BCU2_X]>;
def LVXWR_BCU2_TINY_LSU : SchedWriteRes<[LVXLsuPR, LVXBcuPR]> { let ReleaseAtCycles = [1, 2]; }
def : ItinRW<[LVXWR_BCU2_TINY_LSU], [BCU2_TINY_LSU]>;
def LVXWR_ALU_TINY : SchedWriteRes<[LVXTinyPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_ALU_TINY], [ALU_TINY]>;
def LVXWR_ALU_TINY_X : SchedWriteRes<[LVXTinyPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_ALU_TINY_X], [ALU_TINY_X]>;
def LVXWR_ALU_TINY_Y : SchedWriteRes<[LVXTinyPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_ALU_TINY_Y], [ALU_TINY_Y]>;
def LVXWR_ALU_TINY_AUXR : SchedWriteRes<[LVXTinyPR, LVXAuxrPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_ALU_TINY_AUXR], [ALU_TINY_AUXR]>;
def LVXWR_ALU_LITE : SchedWriteRes<[LVXTinyPR, LVXLitePR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_ALU_LITE], [ALU_LITE]>;
def LVXWR_ALU_LITE_X : SchedWriteRes<[LVXTinyPR, LVXLitePR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_ALU_LITE_X], [ALU_LITE_X]>;
def LVXWR_ALU_LITE_Y : SchedWriteRes<[LVXTinyPR, LVXLitePR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_ALU_LITE_Y], [ALU_LITE_Y]>;
def LVXWR_ALU_LITE_MISC : SchedWriteRes<[LVXTinyPR, LVXLitePR, LVXMiscPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_ALU_LITE_MISC], [ALU_LITE_MISC]>;
def LVXWR_ALU_FULL : SchedWriteRes<[LVXTinyPR, LVXLitePR, LVXFullPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_ALU_FULL], [ALU_FULL]>;
def LVXWR_ALU_FULL_X : SchedWriteRes<[LVXTinyPR, LVXLitePR, LVXFullPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_ALU_FULL_X], [ALU_FULL_X]>;
def LVXWR_ALU_FULL_Y : SchedWriteRes<[LVXTinyPR, LVXLitePR, LVXFullPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_ALU_FULL_Y], [ALU_FULL_Y]>;
def LVXWR_LSU : SchedWriteRes<[LVXLsuPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_LSU], [LSU]>;
def LVXWR_LSU_X : SchedWriteRes<[LVXLsuPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_LSU_X], [LSU_X]>;
def LVXWR_LSU_Y : SchedWriteRes<[LVXLsuPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_LSU_Y], [LSU_Y]>;
def LVXWR_LSU_MEMW_ACCR : SchedWriteRes<[LVXLsuPR, LVXMemwPR, LVXAccrPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_ACCR], [LSU_MEMW_ACCR]>;
def LVXWR_LSU_MEMW_ACCR_X : SchedWriteRes<[LVXLsuPR, LVXMemwPR, LVXAccrPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_ACCR_X], [LSU_MEMW_ACCR_X]>;
def LVXWR_LSU_MEMW_ACCR_Y : SchedWriteRes<[LVXLsuPR, LVXMemwPR, LVXAccrPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_ACCR_Y], [LSU_MEMW_ACCR_Y]>;
def LVXWR_LSU2_MEMW : SchedWriteRes<[LVXLsuPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW], [LSU2_MEMW]>;
def LVXWR_LSU2_MEMW_X : SchedWriteRes<[LVXLsuPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_X], [LSU2_MEMW_X]>;
def LVXWR_LSU2_MEMW_Y : SchedWriteRes<[LVXLsuPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_Y], [LSU2_MEMW_Y]>;
def LVXWR_LSU_AUXR : SchedWriteRes<[LVXLsuPR, LVXAuxrPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR], [LSU_AUXR]>;
def LVXWR_LSU_AUXR_X : SchedWriteRes<[LVXLsuPR, LVXAuxrPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR_X], [LSU_AUXR_X]>;
def LVXWR_LSU_AUXR_Y : SchedWriteRes<[LVXLsuPR, LVXAuxrPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR_Y], [LSU_AUXR_Y]>;
def LVXWR_LSU_MEMW_AUXR : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXR], [LSU_MEMW_AUXR]>;
def LVXWR_LSU_MEMW_AUXR_X : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXR_X], [LSU_MEMW_AUXR_X]>;
def LVXWR_LSU_MEMW_AUXR_Y : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXR_Y], [LSU_MEMW_AUXR_Y]>;
def LVXWR_LSU2_MEMW_AUXR : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR], [LSU2_MEMW_AUXR]>;
def LVXWR_LSU2_MEMW_AUXR_X : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR_X], [LSU2_MEMW_AUXR_X]>;
def LVXWR_LSU2_MEMW_AUXR_Y : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR_Y], [LSU2_MEMW_AUXR_Y]>;
def LVXWR_LSU_MEMW_AUXW : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXW], [LSU_MEMW_AUXW]>;
def LVXWR_LSU_MEMW_AUXW_X : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXW_X], [LSU_MEMW_AUXW_X]>;
def LVXWR_LSU_MEMW_AUXW_Y : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_MEMW_AUXW_Y], [LSU_MEMW_AUXW_Y]>;
def LVXWR_LSU2_MEMW_AUXW : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXW], [LSU2_MEMW_AUXW]>;
def LVXWR_LSU2_MEMW_AUXW_X : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXW_X], [LSU2_MEMW_AUXW_X]>;
def LVXWR_LSU2_MEMW_AUXW_Y : SchedWriteRes<[LVXLsuPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXW_Y], [LSU2_MEMW_AUXW_Y]>;
def LVXWR_LSU_AUXW : SchedWriteRes<[LVXLsuPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXW], [LSU_AUXW]>;
def LVXWR_LSU_AUXW_X : SchedWriteRes<[LVXLsuPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXW_X], [LSU_AUXW_X]>;
def LVXWR_LSU_AUXW_Y : SchedWriteRes<[LVXLsuPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXW_Y], [LSU_AUXW_Y]>;
def LVXWR_LSU_AUXR_AUXW : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR_AUXW], [LSU_AUXR_AUXW]>;
def LVXWR_LSU_AUXR_AUXW_X : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR_AUXW_X], [LSU_AUXR_AUXW_X]>;
def LVXWR_LSU_AUXR_AUXW_Y : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_LSU_AUXR_AUXW_Y], [LSU_AUXR_AUXW_Y]>;
def LVXWR_LSU2_MEMW_AUXR_AUXW : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR_AUXW], [LSU2_MEMW_AUXR_AUXW]>;
def LVXWR_LSU2_MEMW_AUXR_AUXW_X : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR_AUXW_X], [LSU2_MEMW_AUXR_AUXW_X]>;
def LVXWR_LSU2_MEMW_AUXR_AUXW_Y : SchedWriteRes<[LVXLsuPR, LVXAuxrPR, LVXAuxwPR, LVXMemwPR]> { let ReleaseAtCycles = [2, 1, 1, 1]; }
def : ItinRW<[LVXWR_LSU2_MEMW_AUXR_AUXW_Y], [LSU2_MEMW_AUXR_AUXW_Y]>;
def LVXWR_EXT : SchedWriteRes<[LVXExtPR]> { let ReleaseAtCycles = [1]; }
def : ItinRW<[LVXWR_EXT], [EXT]>;
def LVXWR_EXT_COMP : SchedWriteRes<[LVXCompPR, LVXExtPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_EXT_COMP], [EXT_COMP]>;
def LVXWR_EXT_MISC : SchedWriteRes<[LVXExtPR, LVXMiscPR]> { let ReleaseAtCycles = [1, 1]; }
def : ItinRW<[LVXWR_EXT_MISC], [EXT_MISC]>;
def LVXWR_EXT_MISC_AUXW : SchedWriteRes<[LVXExtPR, LVXAuxwPR, LVXMiscPR]> { let ReleaseAtCycles = [1, 1, 1]; }
def : ItinRW<[LVXWR_EXT_MISC_AUXW], [EXT_MISC_AUXW]>;
} // SchedModel = LVXModel
