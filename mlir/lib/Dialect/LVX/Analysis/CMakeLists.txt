add_mlir_dialect_library(MLIRLVXAnalysis
  LiveIntervals.cpp
  ParametricLabelCorrecting.cpp
  PipelineConstruction.cpp
  AddressAnalysis.cpp
  CrossStageValues.cpp
  MemoryObjects.cpp

  ADDITIONAL_HEADER_DIRS
  ${MLIR_MAIN_INCLUDE_DIR}/mlir/Dialect/LVX

  LINK_LIBS PUBLIC
  MLIRAnalysis
  MLIRFuncDialect
  MLIRSideEffectInterfaces
  MLIRViewLikeInterface
  MLIRIR
  MLIRLVXDialect
  MLIRLVXFuncDialect
  MLIRLVXSCFDialect
  MLIRTransformUtils
)
