#ifndef LLVM_LIB_TARGET_MCS51_MCS51ISELLOWERING_H
#define LLVM_LIB_TARGET_MCS51_MCS51ISELLOWERING_H

#include "llvm/CodeGen/TargetLowering.h"

namespace llvm {

class MCS51Subtarget;
class MachineBasicBlock;
class MachineInstr;

class MCS51TargetLowering final : public TargetLowering {
public:
  MCS51TargetLowering(const TargetMachine &TM,
                      const MCS51Subtarget &STI);

  EVT getSetCCResultType(const DataLayout &DL, LLVMContext &Context,
                         EVT VT) const override;

  std::pair<unsigned, const TargetRegisterClass *>
  getRegForInlineAsmConstraint(const TargetRegisterInfo *TRI,
                               StringRef Constraint, MVT VT) const override;
  ConstraintType getConstraintType(StringRef Constraint) const override;

  ShiftLegalizationStrategy
  preferredShiftLegalizationStrategy(SelectionDAG &DAG, SDNode *N,
                                     unsigned ExpansionFactor) const override;
  bool areJTsAllowed(const Function *Fn) const override;
  bool isSuitableForJumpTable(const SwitchInst *SI, uint64_t NumCases,
                              uint64_t Range, ProfileSummaryInfo *PSI,
                              BlockFrequencyInfo *BFI) const override;
  unsigned getJumpTableEncoding() const override;

  // A symbol plus a constant is a single relocated address.
  bool isOffsetFoldingLegal(const GlobalAddressSDNode *) const override {
    return true;
  }
  SDValue LowerOperation(SDValue Op, SelectionDAG &DAG) const override;
  SDValue PerformDAGCombine(SDNode *N, DAGCombinerInfo &DCI) const override;
  void ReplaceNodeResults(SDNode *N, SmallVectorImpl<SDValue> &Results,
                          SelectionDAG &DAG) const override;

  SDValue LowerFormalArguments(SDValue Chain, CallingConv::ID CallConv,
                               bool IsVarArg,
                               const SmallVectorImpl<ISD::InputArg> &Ins,
                               const SDLoc &DL, SelectionDAG &DAG,
                               SmallVectorImpl<SDValue> &InVals) const override;

  SDValue LowerCall(CallLoweringInfo &CLI,
                    SmallVectorImpl<SDValue> &InVals) const override;
  SDValue LowerVASTART(SDValue Op, SelectionDAG &DAG) const;
  SDValue LowerVAARG(SDValue Op, SelectionDAG &DAG) const;

  bool CanLowerReturn(CallingConv::ID CallConv, MachineFunction &MF,
                      bool IsVarArg,
                      const SmallVectorImpl<ISD::OutputArg> &Outs,
                      LLVMContext &Context, const Type *RetTy) const override;

  SDValue LowerReturn(SDValue Chain, CallingConv::ID CallConv, bool IsVarArg,
                      const SmallVectorImpl<ISD::OutputArg> &Outs,
                      const SmallVectorImpl<SDValue> &OutVals,
                      const SDLoc &DL, SelectionDAG &DAG) const override;

  MachineBasicBlock *EmitInstrWithCustomInserter(
      MachineInstr &MI, MachineBasicBlock *MBB) const override;

private:
  MachineBasicBlock *emitCustomInserter(MachineInstr &MI,
                                        MachineBasicBlock *MBB) const;

  const MCS51Subtarget &STI;
};

} // namespace llvm

#endif
