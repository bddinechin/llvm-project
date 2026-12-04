add_mlir_dialect_library(MLIRLVXTransforms
  AffineSafelen.cpp
  Combine.cpp
  LowerVectorTransfers.cpp
  RegisterAllocation.cpp
  IfConvert.cpp
  SCFToCF.cpp
  DecomposedPipeline.cpp
  ModuloScheduling.cpp
  RCMS.cpp
  Pipeline.cpp
  Schedule.cpp
  UncachedLoads.cpp
  Unroll.cpp
  Coalesce.cpp
  EmitAsm.cpp

  ADDITIONAL_HEADER_DIRS
  ${MLIR_MAIN_INCLUDE_DIR}/mlir/Dialect/LVX/Transforms

  DEPENDS
  MLIRLVXTransformsIncGen

  LINK_LIBS PUBLIC
  MLIRIR
  MLIRPass
  MLIRTransforms
  MLIRLVXAnalysis
  MLIRLVXDialect
  MLIRLVXCFDialect
  MLIRLVXFuncDialect
  MLIRLVXSCFDialect
  MLIRAffineAnalysis
  MLIRAffineDialect
  MLIRFuncDialect
  MLIRLinalgTransforms
  MLIRMemRefDialect
  MLIRSCFDialect
  MLIRVectorDialect
  MLIRVectorTransforms
  )
