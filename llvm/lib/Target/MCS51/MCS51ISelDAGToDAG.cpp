#include "MCS51TargetMachine.h"
#include "MCS51.h"
#include "MCTargetDesc/MCS51MCTargetDesc.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/SelectionDAGISel.h"
#include "llvm/CodeGen/SelectionDAGNodes.h"
#include "llvm/Support/Compiler.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/Support/Casting.h"

#define DEBUG_TYPE "mcs51-isel"

using namespace llvm;

static SDValue getMCS51AbsoluteAddress(SelectionDAG &DAG, SDValue Addr,
                                       SDLoc DL, bool AllowConstant,
                                       bool &IsGlobal) {
  int64_t Offset = 0;
  while (Addr) {
    if (Addr.getOpcode() == ISD::ADDRSPACECAST ||
        Addr.getOpcode() == ISD::BITCAST) {
      Addr = Addr.getOperand(0);
      continue;
    }
    if (Addr.getOpcode() == ISD::ADD) {
      if (auto *C = dyn_cast<ConstantSDNode>(Addr.getOperand(0))) {
        Offset += C->getSExtValue();
        Addr = Addr.getOperand(1);
        continue;
      }
      if (auto *C = dyn_cast<ConstantSDNode>(Addr.getOperand(1))) {
        Offset += C->getSExtValue();
        Addr = Addr.getOperand(0);
        continue;
      }
    }
    break;
  }

  if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr)) {
    IsGlobal = true;
    return DAG.getTargetGlobalAddress(GA->getGlobal(), DL, MVT::i16,
                                      GA->getOffset() + Offset,
                                      GA->getTargetFlags());
  }
  if (Addr.getOpcode() == ISD::TargetGlobalAddress) {
    IsGlobal = true;
    auto *GA = cast<GlobalAddressSDNode>(Addr);
    return DAG.getTargetGlobalAddress(GA->getGlobal(), DL, MVT::i16,
                                      GA->getOffset() + Offset,
                                      GA->getTargetFlags());
  }
  if (AllowConstant)
    if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      return DAG.getTargetConstant(C->getZExtValue() + Offset, DL, MVT::i16);
  return SDValue();
}

namespace {
static bool getFrameAddress(SDValue Ptr, int &FI, int64_t &Offset) {
  Offset = 0;
  if (Ptr.getOpcode() == ISD::FrameIndex) {
    FI = cast<FrameIndexSDNode>(Ptr)->getIndex();
    return true;
  }
  if (Ptr.getOpcode() != ISD::ADD)
    return false;
  SDValue Base = Ptr.getOperand(0);
  SDValue Displacement = Ptr.getOperand(1);
  if (Base.getOpcode() != ISD::FrameIndex) {
    std::swap(Base, Displacement);
    if (Base.getOpcode() != ISD::FrameIndex)
      return false;
  }
  auto *C = dyn_cast<ConstantSDNode>(Displacement);
  if (!C)
    return false;
  FI = cast<FrameIndexSDNode>(Base)->getIndex();
  Offset = C->getSExtValue();
  // Frame addresses are formed with an 8-bit ADD, so displacements from -128
  // through 255 have a valid modulo-256 encoding.
  return Offset >= -128 && Offset <= 255;
}

static bool collectFrameAddress(SDValue Ptr, int &FI, bool &HasFI,
                                int64_t &Offset,
                                SmallVectorImpl<SDValue> &Indices) {
  if (Ptr.getOpcode() == ISD::FrameIndex) {
    if (HasFI)
      return false;
    FI = cast<FrameIndexSDNode>(Ptr)->getIndex();
    HasFI = true;
    return true;
  }
  if (Ptr.getOpcode() == ISD::ADD) {
    for (SDValue Operand : Ptr->ops()) {
      if (auto *C = dyn_cast<ConstantSDNode>(Operand)) {
        Offset += C->getSExtValue();
        continue;
      }
      if (!collectFrameAddress(Operand, FI, HasFI, Offset, Indices))
        return false;
    }
    return true;
  }
  if (isa<ConstantSDNode>(Ptr)) {
    Offset += cast<ConstantSDNode>(Ptr)->getSExtValue();
    return true;
  }
  Indices.push_back(Ptr);
  return true;
}

static bool getIndexedFrameAddress(SDValue Ptr, int &FI, int64_t &Offset,
                                   SDValue &Index) {
  bool HasFI = false;
  SmallVector<SDValue, 4> Indices;
  Offset = 0;
  if (!collectFrameAddress(Ptr, FI, HasFI, Offset, Indices) || !HasFI ||
      Indices.size() != 1 || Offset < -128 || Offset > 255)
    return false;
  Index = Indices.front();
  return Index.getValueType() == MVT::i16;
}

static SDValue stripToggleValueCasts(SDValue Value) {
  while (Value &&
         (Value.getOpcode() == ISD::TRUNCATE ||
          Value.getOpcode() == ISD::ZERO_EXTEND ||
          Value.getOpcode() == ISD::SIGN_EXTEND ||
          Value.getOpcode() == ISD::ANY_EXTEND)) {
    if (!Value.hasOneUse())
      return SDValue();
    Value = Value.getOperand(0);
  }
  return Value;
}

static SDValue getBitToggleLoad(SDValue Value) {
  Value = stripToggleValueCasts(Value);
  if (!Value || !Value.hasOneUse())
    return SDValue();

  if (Value.getOpcode() == ISD::XOR) {
    SDValue LHS = Value.getOperand(0);
    SDValue RHS = Value.getOperand(1);
    auto IsOne = [](SDValue V) {
      auto *C = dyn_cast<ConstantSDNode>(V);
      return C && C->getZExtValue() == 1;
    };
    if (IsOne(LHS))
      Value = stripToggleValueCasts(RHS);
    else if (IsOne(RHS))
      Value = stripToggleValueCasts(LHS);
    else
      return SDValue();
  } else if (Value.getOpcode() == MCS51ISD::CMPEQ8) {
    SDValue LHS = Value.getOperand(0);
    SDValue RHS = Value.getOperand(1);
    auto IsZero = [](SDValue V) {
      auto *C = dyn_cast<ConstantSDNode>(V);
      return C && C->isZero();
    };
    if (IsZero(LHS))
      Value = stripToggleValueCasts(RHS);
    else if (IsZero(RHS))
      Value = stripToggleValueCasts(LHS);
    else
      return SDValue();
  } else {
    return SDValue();
  }

  return Value && isa<LoadSDNode>(Value.getNode()) ? Value : SDValue();
}

class MCS51DAGToDAGISel final : public SelectionDAGISel {
public:
  MCS51DAGToDAGISel(MCS51TargetMachine &TM, CodeGenOptLevel OL)
      : SelectionDAGISel(TM, OL) {}

  void SelectCode(SDNode *N);
  bool CheckNodePredicate(SDValue Op, unsigned PredNo) const override;
  bool selectXDataMemory(SDNode *N);
  bool SelectInlineAsmMemoryOperand(const SDValue &Op,
                                    InlineAsm::ConstraintCode ConstraintCode,
                                    std::vector<SDValue> &OutOps) override;
  void Select(SDNode *N) override {
    if (N->isMachineOpcode()) {
      N->setNodeId(-1);
      return;
    }
    SDLoc DL(N);
    if (N->getOpcode() == ISD::ADDRSPACECAST) {
      auto *Cast = cast<AddrSpaceCastSDNode>(N);
      unsigned SrcAS = Cast->getSrcAddressSpace();
      unsigned DstAS = Cast->getDestAddressSpace();
      if (SrcAS == MCS51::Default && DstAS == MCS51::IData) {
        int FI;
        SDValue Index;
        int64_t Offset;
        if (getIndexedFrameAddress(Cast->getOperand(0), FI, Offset, Index)) {
          if (Index.getValueType() != MVT::i8)
            Index = CurDAG->getNode(ISD::TRUNCATE, DL, MVT::i8, Index);
          SDValue Ops[] = {
              CurDAG->getTargetFrameIndex(FI, MVT::i16),
              CurDAG->getTargetConstant(Offset, DL, MVT::i8), Index};
          SDNode *Res = CurDAG->getMachineNode(MCS51::FRAMEADDR8_INDEX, DL,
                                               N->getVTList(), Ops);
          ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
          CurDAG->RemoveDeadNode(N);
          return;
        }
        int FrameFI;
        int64_t FrameOffset;
        if (getFrameAddress(Cast->getOperand(0), FrameFI, FrameOffset)) {
          SDValue Ops[] = {
              CurDAG->getTargetFrameIndex(FrameFI, MVT::i16),
              CurDAG->getTargetConstant(FrameOffset, DL, MVT::i8)};
          SDNode *Res = CurDAG->getMachineNode(MCS51::FRAMEADDR8, DL,
                                               N->getVTList(), Ops);
          ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
          CurDAG->RemoveDeadNode(N);
          return;
        }
      }
      EVT SrcVT = N->getOperand(0).getValueType();
      EVT DstVT = N->getValueType(0);
      if (SrcVT == DstVT) {
        ReplaceUses(SDValue(N, 0), N->getOperand(0));
        CurDAG->RemoveDeadNode(N);
        return;
      }
      if (SrcVT == MVT::i8 && DstVT == MVT::i16) {
        bool UseAlias = (SrcAS == MCS51::IData || SrcAS == MCS51::Data) &&
                        DstAS == MCS51::Default &&
                        CurDAG->getMachineFunction().getTarget().getTargetCPU()
                            .equals_insensitive("cc2530");
        auto ByteConstant = [&](unsigned Value) {
          return SDValue(CurDAG->getMachineNode(
                             MCS51::MOV_RN_IMM, DL, MVT::i8,
                             CurDAG->getTargetConstant(Value, DL, MVT::i8)),
                         0);
        };
        SDValue High = ByteConstant(UseAlias ? 0x1f : 0);
        if (UseAlias) {
          int FI;
          int64_t Offset;
          if (!getFrameAddress(N->getOperand(0), FI, Offset)) {
            // Preserve the null pointer when the IDATA address is zero.
            SDValue Values[] = {N->getOperand(0), High, ByteConstant(0)};
            High = SDValue(CurDAG->getMachineNode(MCS51::SELECT8, DL,
                                                  MVT::i8, Values), 0);
          }
        }
        SDValue Ops[] = {N->getOperand(0), High};
        SDNode *Res = CurDAG->getMachineNode(MCS51::BUILDPAIR16, DL,
                                             N->getVTList(), Ops);
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        CurDAG->RemoveDeadNode(N);
        return;
      }
      if (SrcVT == MVT::i16 && DstVT == MVT::i8) {
        SDNode *Res = CurDAG->getMachineNode(MCS51::TRUNC16TO8, DL,
                                             N->getVTList(),
                                             N->getOperand(0));
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        CurDAG->RemoveDeadNode(N);
        return;
      }
    }
    // An LLVM alloca can itself use the default pointer address space.
    // If its address escapes on CC2530, materialize the SRAM alias instead
    // of treating the 8-bit stack offset as an XDATA address in page zero.
    if (N->getOpcode() == ISD::FrameIndex &&
        N->getValueType(0) == MVT::i16 &&
        CurDAG->getMachineFunction().getTarget().getTargetCPU()
            .equals_insensitive("cc2530")) {
      int FI = cast<FrameIndexSDNode>(N)->getIndex();
      SDValue Low = SDValue(CurDAG->getMachineNode(
          MCS51::FRAMEADDR8, DL, MVT::i8,
          CurDAG->getTargetFrameIndex(FI, MVT::i16),
          CurDAG->getTargetConstant(0, DL, MVT::i8)), 0);
      SDValue High = SDValue(CurDAG->getMachineNode(
          MCS51::MOV_RN_IMM, DL, MVT::i8,
          CurDAG->getTargetConstant(0x1f, DL, MVT::i8)), 0);
      SDValue Ops[] = {Low, High};
      SDNode *Res = CurDAG->getMachineNode(MCS51::BUILDPAIR16, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == ISD::FrameIndex &&
        N->getValueType(0) == MVT::i8) {
      int FI = cast<FrameIndexSDNode>(N)->getIndex();
      SDValue Ops[] = {
          CurDAG->getTargetFrameIndex(FI, MVT::i16),
          CurDAG->getTargetConstant(0, DL, MVT::i8)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::FRAMEADDR8, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    // The address of a DATA, IDATA or PDATA object is a single byte. BIT and
    // SFR objects have no indirectly addressable location and stay rejected.
    if (N->getOpcode() == ISD::GlobalAddress &&
        N->getValueType(0) == MVT::i8 &&
        (cast<GlobalAddressSDNode>(N)->getGlobal()->getAddressSpace() ==
             MCS51::Data ||
         cast<GlobalAddressSDNode>(N)->getGlobal()->getAddressSpace() ==
             MCS51::PData ||
         cast<GlobalAddressSDNode>(N)->getGlobal()->getAddressSpace() ==
             MCS51::IData)) {
      auto *GA = cast<GlobalAddressSDNode>(N);
      // The byte address is a modulo-256 value, but its R_8051_8 relocation
      // requires symbol + addend to lie in 0-255. Reassociation can fold an
      // offset that leaves the object into the symbol (pb[k - 5] becomes
      // (pb - 5) + k), which then fails to link for an object near address 0.
      // Only offsets within the object, or one past its end, are folded; the
      // rest is added in a register with the same 8-bit wrap-around.
      int64_t Offset = GA->getOffset();
      Type *ObjectType = GA->getGlobal()->getValueType();
      bool InObject =
          Offset >= 0 && ObjectType->isSized() &&
          static_cast<uint64_t>(Offset) <=
              CurDAG->getDataLayout().getTypeAllocSize(ObjectType)
                  .getFixedValue();
      int64_t Folded = InObject ? Offset : 0;
      SDValue Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, Folded, GA->getTargetFlags());
      SDNode *Res = CurDAG->getMachineNode(MCS51::MOV_RN_IMM, DL,
                                           N->getVTList(), Addr);
      if (Folded != Offset)
        Res = CurDAG->getMachineNode(
            MCS51::ADD8ri, DL, MVT::i8, SDValue(Res, 0),
            CurDAG->getTargetConstant(static_cast<uint8_t>(Offset - Folded),
                                      DL, MVT::i8));
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == ISD::GlobalAddress &&
        N->getValueType(0) == MVT::i16) {
      auto *GA = cast<GlobalAddressSDNode>(N);
      SDValue Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i16, GA->getOffset(),
          GA->getTargetFlags());
      SDNode *Res = CurDAG->getMachineNode(MCS51::LDI16, DL,
                                           N->getVTList(), Addr);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == ISD::BUILD_PAIR &&
        N->getValueType(0) == MVT::i16) {
      SDValue Ops[] = {N->getOperand(0), N->getOperand(1)};
      // A byte read from a DATA/SFR address goes straight into the pair.
      for (SDValue &Op : Ops) {
        auto *LD = dyn_cast<LoadSDNode>(Op.getNode());
        if (!LD || Op.getResNo() != 0 || !Op.hasOneUse() ||
            LD->isIndexed() || LD->getExtensionType() != ISD::NON_EXTLOAD ||
            LD->getMemoryVT() != MVT::i8 ||
            (LD->getAddressSpace() != MCS51::Data &&
             LD->getAddressSpace() != MCS51::SFR))
          continue;
        SDValue Addr = LD->getBasePtr();
        if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
          Addr = CurDAG->getTargetGlobalAddress(GA->getGlobal(), DL, MVT::i8,
                                                GA->getOffset(),
                                                GA->getTargetFlags());
        else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
          Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
        else
          continue;
        SDValue LoadOps[] = {Addr, LD->getChain()};
        SDNode *Load = CurDAG->getMachineNode(
            MCS51::LOADDIRECT8IM, DL, LD->getVTList(), LoadOps);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Load),
                               {LD->getMemOperand()});
        ReplaceUses(SDValue(LD, 1), SDValue(Load, 1));
        Op = SDValue(Load, 0);
      }
      SDNode *Res = CurDAG->getMachineNode(MCS51::BUILDPAIR16, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::LOAD_STACK8) {
      SDValue Ops[] = {N->getOperand(1), N->getOperand(0)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOADSTACKARG8, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::LOAD_STACK16) {
      SDValue Ops[] = {N->getOperand(1), N->getOperand(0)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOADSTACKARG16, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::PUSH_ARG8) {
      SDValue Ops[] = {N->getOperand(1), N->getOperand(0)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::PUSHARG8, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::PUSH_ARG16) {
      SDValue Ops[] = {N->getOperand(1), N->getOperand(0)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::PUSHARG16, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::POP_ARG8) {
      SmallVector<SDValue, 3> Ops;
      Ops.push_back(CurDAG->getTargetConstant(0x81, DL, MVT::i32));
      for (const SDValue &Operand : N->ops())
        Ops.push_back(Operand);
      SDNode *Res = CurDAG->getMachineNode(MCS51::POP_ARG_SP, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::XSP_RESTORE) {
      SDValue Ops[] = {N->getOperand(1), N->getOperand(0), N->getOperand(2)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::XSP_RESTORE, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if (N->getOpcode() == MCS51ISD::PUSH_PAD8) {
      SDValue Ops[] = {N->getOperand(0)};
      SDNode *Res = CurDAG->getMachineNode(MCS51::PUSHPAD8, DL,
                                           N->getVTList(), Ops);
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return;
    }
    if ((N->getOpcode() == ISD::LOAD || N->getOpcode() == ISD::STORE) &&
        selectXDataMemory(N))
      return;
    SelectCode(N);
  }
};

bool MCS51DAGToDAGISel::selectXDataMemory(SDNode *N) {
  SDLoc DL(N);
  if (N->getOpcode() == ISD::LOAD) {
    auto *LD = cast<LoadSDNode>(N);
    unsigned AS = LD->getAddressSpace();
    if (AS == MCS51::IData && LD->getMemoryVT() == MVT::i8) {
      SDValue Addr = LD->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() == ISD::TargetGlobalAddress)
        Addr = CurDAG->getTargetGlobalAddress(
            cast<GlobalAddressSDNode>(Addr)->getGlobal(), DL, MVT::i8,
            cast<GlobalAddressSDNode>(Addr)->getOffset(),
            cast<GlobalAddressSDNode>(Addr)->getTargetFlags());
      if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
          Addr.getOpcode() == ISD::TargetConstant) {
        SDValue Ops[] = {Addr, LD->getChain()};
        SDNode *Res = CurDAG->getMachineNode(MCS51::LOADIDATA_GLOBAL8, DL,
                                             N->getVTList(), Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
    if (AS == MCS51::PData &&
        (LD->getMemoryVT() == MVT::i8 || LD->getMemoryVT() == MVT::i16)) {
      SDValue Addr = LD->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() == ISD::TargetGlobalAddress)
        Addr = CurDAG->getTargetGlobalAddress(
            cast<GlobalAddressSDNode>(Addr)->getGlobal(), DL, MVT::i8,
            cast<GlobalAddressSDNode>(Addr)->getOffset(),
            cast<GlobalAddressSDNode>(Addr)->getTargetFlags());
      if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
          Addr.getOpcode() == ISD::TargetConstant) {
        SDValue Ops[] = {Addr, LD->getChain()};
        unsigned Opcode = LD->getMemoryVT() == MVT::i8
                              ? MCS51::LOADPDATA_GLOBAL8
                              : MCS51::LOADPDATA_GLOBAL16;
        SDNode *Res = CurDAG->getMachineNode(Opcode, DL, N->getVTList(), Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
    int FI;
    int64_t Offset;
    SDValue Index;
    if (AS == MCS51::Default && LD->getMemoryVT() == MVT::i8 &&
        getIndexedFrameAddress(LD->getBasePtr(), FI, Offset, Index)) {
      SDValue Ops[] = {CurDAG->getTargetFrameIndex(FI, MVT::i16),
                       CurDAG->getTargetConstant(Offset, DL, MVT::i8), Index,
                       LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOAD_FRAME8_INDEX, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Default && LD->getMemoryVT() == MVT::i8 &&
        getFrameAddress(LD->getBasePtr(), FI, Offset)) {
      SDValue Ops[] = {
          CurDAG->getTargetFrameIndex(FI, MVT::i16),
          CurDAG->getTargetConstant(Offset, DL, MVT::i8), LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOAD_FRAME8, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Default && LD->getMemoryVT() == MVT::i16 &&
        getFrameAddress(LD->getBasePtr(), FI, Offset)) {
      SDValue Ops[] = {
          CurDAG->getTargetFrameIndex(FI, MVT::i16),
          CurDAG->getTargetConstant(Offset, DL, MVT::i8), LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOAD_FRAME16, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Data || AS == MCS51::SFR) {
      unsigned Opcode;
      if (LD->getMemoryVT() == MVT::i8)
        Opcode = MCS51::LOADDIRECT8;
      else if (LD->getMemoryVT() == MVT::i16)
        Opcode = MCS51::LOADDIRECT16;
      else
        report_fatal_error("unsupported MCS-51 direct memory load width");
      SDValue Addr = LD->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
        return false;
      SDValue Ops[] = {Addr, LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(Opcode, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    SDValue Base = LD->getBasePtr();
    if (AS == MCS51::IData && LD->getMemoryVT() == MVT::i16 &&
        (isa<GlobalAddressSDNode>(Base) || isa<ConstantSDNode>(Base) ||
         Base.getOpcode() == ISD::TargetGlobalAddress)) {
      SDValue Addr = LD->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(),
            GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
        return false;
      SDValue Ops[] = {Addr, LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOADIDATA_GLOBAL16, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Bit) {
      if (LD->getMemoryVT() != MVT::i8)
        report_fatal_error("unsupported MCS-51 bit memory load width");
      SDValue Addr = LD->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
        report_fatal_error(
            "MCS-51 bit accesses need a constant or bit-addressed global "
            "address; a variable bit index is not supported");
      SDValue Ops[] = {Addr, LD->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::LOADBIT8, DL,
                                           N->getVTList(), Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Code &&
        (LD->getMemoryVT() == MVT::i8 || LD->getMemoryVT() == MVT::i16)) {
      bool IsGlobal = false;
      SDValue Addr = getMCS51AbsoluteAddress(
          *CurDAG, LD->getBasePtr(), DL, /*AllowConstant=*/true, IsGlobal);
      if (Addr) {
        unsigned Opcode = LD->getMemoryVT() == MVT::i8
                              ? MCS51::LOADCODEABS8
                              : MCS51::LOADCODEABS16;
        SDValue Ops[] = {Addr, LD->getChain()};
        SDNode *Res = CurDAG->getMachineNode(Opcode, DL, N->getVTList(), Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
    if ((AS == MCS51::XData || AS == MCS51::Default) &&
        (LD->getMemoryVT() == MVT::i8 || LD->getMemoryVT() == MVT::i16)) {
      bool IsGlobal = false;
      SDValue Addr = getMCS51AbsoluteAddress(
          *CurDAG, LD->getBasePtr(), DL, AS == MCS51::XData, IsGlobal);
      if (Addr && (AS == MCS51::XData || IsGlobal)) {
        unsigned Opcode = LD->getMemoryVT() == MVT::i8
                              ? MCS51::LOADXABS8
                              : MCS51::LOADXABS16;
        SDValue Ops[] = {Addr, LD->getChain()};
        SDNode *Res = CurDAG->getMachineNode(Opcode, DL, N->getVTList(), Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
      if (AS == MCS51::Default && !Addr) {
        unsigned Opcode = LD->getMemoryVT() == MVT::i8
                              ? MCS51::LOADX8
                              : MCS51::LOADX16;
        SDValue Ops[] = {LD->getBasePtr(), LD->getChain()};
        SDNode *Res = CurDAG->getMachineNode(Opcode, DL, N->getVTList(), Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
    if (AS != MCS51::IData && AS != MCS51::PData &&
        AS != MCS51::XData && AS != MCS51::Code)
      return false;
    unsigned Opcode;
    if (LD->getMemoryVT() == MVT::i8) {
      Opcode = AS == MCS51::IData ? MCS51::LOADI8 :
               AS == MCS51::PData ? MCS51::LOADP8 :
               AS == MCS51::Code ? MCS51::LOADCODE8 : MCS51::LOADX8;
    } else if (LD->getMemoryVT() == MVT::i16 && AS == MCS51::IData) {
      Opcode = MCS51::LOADI16;
    } else if (LD->getMemoryVT() == MVT::i16 && AS == MCS51::PData) {
      Opcode = MCS51::LOADP16;
    } else if (LD->getMemoryVT() == MVT::i16 && AS == MCS51::XData) {
      Opcode = MCS51::LOADX16;
    } else if (LD->getMemoryVT() == MVT::i16 && AS == MCS51::Code) {
      Opcode = MCS51::LOADCODE16;
    } else {
      report_fatal_error(
          Twine("unsupported MCS-51 memory load width/address space: ") +
          Twine(LD->getMemoryVT().getSizeInBits()) + " bits in address space " +
          Twine(AS) + " in function '" + MF->getName() + "'");
    }
    SDValue Ops[] = {LD->getBasePtr(), LD->getChain()};
    SDNode *Res = CurDAG->getMachineNode(Opcode, DL, N->getVTList(), Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {LD->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    ReplaceUses(SDValue(N, 1), SDValue(Res, 1));
    CurDAG->RemoveDeadNode(N);
    return true;
  }

  auto *ST = cast<StoreSDNode>(N);
  unsigned AS = ST->getAddressSpace();
  if (AS == MCS51::Bit && ST->getMemoryVT() == MVT::i8) {
    SDValue ToggleLoadValue = getBitToggleLoad(ST->getValue());
    auto *LD = ToggleLoadValue ? dyn_cast<LoadSDNode>(ToggleLoadValue.getNode())
                               : nullptr;
    if (LD && LD->getAddressSpace() == MCS51::Bit &&
        LD->getMemoryVT() == MVT::i8 &&
        LD->getBasePtr() == ST->getBasePtr() &&
        ToggleLoadValue.hasOneUse() && SDValue(LD, 1).hasOneUse() &&
        ST->getChain() == SDValue(LD, 1)) {
      SDValue Addr = ST->getBasePtr();
      if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
        Addr = CurDAG->getTargetGlobalAddress(
            GA->getGlobal(), DL, MVT::i8, GA->getOffset(),
            GA->getTargetFlags());
      else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
        Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
      else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
        Addr = SDValue();

      if (Addr) {
        SDValue Ops[] = {Addr, LD->getChain()};
        SDNode *Res = CurDAG->getMachineNode(MCS51::CPL_BIT, DL, MVT::Other,
                                             Ops);
        MachineMemOperand *MemRefs[] = {LD->getMemOperand(),
                                        ST->getMemOperand()};
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), MemRefs);
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
  }
  if (AS == MCS51::PData &&
      (ST->getMemoryVT() == MVT::i8 || ST->getMemoryVT() == MVT::i16)) {
    SDValue Addr = ST->getBasePtr();
    if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
      Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
    else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
    else if (Addr.getOpcode() == ISD::TargetGlobalAddress)
      Addr = CurDAG->getTargetGlobalAddress(
          cast<GlobalAddressSDNode>(Addr)->getGlobal(), DL, MVT::i8,
          cast<GlobalAddressSDNode>(Addr)->getOffset(),
          cast<GlobalAddressSDNode>(Addr)->getTargetFlags());
    if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
        Addr.getOpcode() == ISD::TargetConstant) {
      SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
      unsigned Opcode = ST->getMemoryVT() == MVT::i8
                            ? MCS51::STOREPDATA_GLOBAL8
                            : MCS51::STOREPDATA_GLOBAL16;
      SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
  }
  if (AS == MCS51::IData && ST->getMemoryVT() == MVT::i16) {
    SDValue Addr = ST->getBasePtr();
    if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
      Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
    else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
    else if (Addr.getOpcode() == ISD::TargetGlobalAddress)
      Addr = CurDAG->getTargetGlobalAddress(
          cast<GlobalAddressSDNode>(Addr)->getGlobal(), DL, MVT::i8,
          cast<GlobalAddressSDNode>(Addr)->getOffset(),
          cast<GlobalAddressSDNode>(Addr)->getTargetFlags());
    if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
        Addr.getOpcode() == ISD::TargetConstant) {
      SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::STOREIDATA_GLOBAL16, DL,
                                           MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
  }
  if (AS == MCS51::IData && ST->getMemoryVT() == MVT::i8) {
    SDValue Addr = ST->getBasePtr();
    if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
      Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
    else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
    else if (Addr.getOpcode() == ISD::TargetGlobalAddress)
      Addr = CurDAG->getTargetGlobalAddress(
          cast<GlobalAddressSDNode>(Addr)->getGlobal(), DL, MVT::i8,
          cast<GlobalAddressSDNode>(Addr)->getOffset(),
          cast<GlobalAddressSDNode>(Addr)->getTargetFlags());
    if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
        Addr.getOpcode() == ISD::TargetConstant) {
      SDValue Value = ST->getValue();
      if (Value.getNode()->isMachineOpcode() &&
          Value.getNode()->getMachineOpcode() == MCS51::MOV_A_IMM)
        Value = Value.getNode()->getOperand(0);
      if (auto *C = dyn_cast<ConstantSDNode>(Value)) {
        SDValue Ops[] = {
            Addr,
            CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8),
            ST->getChain()};
        SDNode *Res = CurDAG->getMachineNode(MCS51::STOREIDATA_GLOBAL8_IMM,
                                             DL, MVT::Other, Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res),
                               {ST->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    }
    if (Addr.getOpcode() == ISD::TargetGlobalAddress ||
        Addr.getOpcode() == ISD::TargetConstant) {
      SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
      SDNode *Res = CurDAG->getMachineNode(MCS51::STOREIDATA_GLOBAL8, DL,
                                           MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
  }
  if (AS == MCS51::Code)
    report_fatal_error("cannot store to MCS-51 code memory");
  if (AS == MCS51::Bit) {
    if (ST->getMemoryVT() != MVT::i8)
      report_fatal_error("unsupported MCS-51 bit memory store width");
    SDValue Addr = ST->getBasePtr();
    if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
      Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
    else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
    else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
      report_fatal_error(
          "MCS-51 bit accesses need a constant or bit-addressed global "
          "address; a variable bit index is not supported");
    if (auto *C = dyn_cast<ConstantSDNode>(ST->getValue())) {
      unsigned Opcode = (C->getZExtValue() & 1) ? MCS51::SETB_BIT
                                                : MCS51::CLR_BIT;
      SDValue Ops[] = {Addr, ST->getChain()};
      SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(MCS51::STOREBIT8, DL, MVT::Other,
                                         Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  int FI;
  int64_t Offset;
  SDValue Index;
  if (AS == MCS51::Default && ST->getMemoryVT() == MVT::i8 &&
      getIndexedFrameAddress(ST->getBasePtr(), FI, Offset, Index)) {
    SDValue Ops[] = {CurDAG->getTargetFrameIndex(FI, MVT::i16),
                     CurDAG->getTargetConstant(Offset, DL, MVT::i8), Index,
                     ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(MCS51::STORE_FRAME8_INDEX, DL,
                                         MVT::Other, Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  if (AS == MCS51::Default && ST->getMemoryVT() == MVT::i8 &&
      getFrameAddress(ST->getBasePtr(), FI, Offset)) {
    SDValue Ops[] = {CurDAG->getTargetFrameIndex(FI, MVT::i16),
                     CurDAG->getTargetConstant(Offset, DL, MVT::i8),
                     ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(MCS51::STORE_FRAME8, DL,
                                         MVT::Other, Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  if (AS == MCS51::Default && ST->getMemoryVT() == MVT::i16 &&
      getFrameAddress(ST->getBasePtr(), FI, Offset)) {
    SDValue Ops[] = {CurDAG->getTargetFrameIndex(FI, MVT::i16),
                     CurDAG->getTargetConstant(Offset, DL, MVT::i8),
                     ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(MCS51::STORE_FRAME16, DL,
                                         MVT::Other, Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  if (AS == MCS51::Data || AS == MCS51::SFR) {
    unsigned Opcode;
    if (ST->getMemoryVT() == MVT::i8)
      Opcode = MCS51::STOREDIRECT8;
    else if (ST->getMemoryVT() == MVT::i16)
      Opcode = MCS51::STOREDIRECT16;
    else
      report_fatal_error("unsupported MCS-51 direct memory store width");
    SDValue Addr = ST->getBasePtr();
    if (auto *GA = dyn_cast<GlobalAddressSDNode>(Addr))
      Addr = CurDAG->getTargetGlobalAddress(
          GA->getGlobal(), DL, MVT::i8, GA->getOffset(), GA->getTargetFlags());
    else if (auto *C = dyn_cast<ConstantSDNode>(Addr))
      Addr = CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8);
    else if (Addr.getOpcode() != ISD::TargetGlobalAddress)
      return false;
    if (ST->getMemoryVT() == MVT::i8)
      if (auto *C = dyn_cast<ConstantSDNode>(ST->getValue())) {
        SDValue Ops[] = {
            Addr,
            CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8),
            ST->getChain()};
        SDNode *Res = CurDAG->getMachineNode(MCS51::MOV_DIRECT_IMM, DL,
                                             MVT::Other, Ops);
        CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res),
                               {ST->getMemOperand()});
        ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
        CurDAG->RemoveDeadNode(N);
        return true;
      }
    SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(Opcode, DL,
                                         MVT::Other, Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  if ((AS == MCS51::XData || AS == MCS51::Default) &&
      (ST->getMemoryVT() == MVT::i8 || ST->getMemoryVT() == MVT::i16)) {
    bool IsGlobal = false;
    SDValue Addr = getMCS51AbsoluteAddress(
        *CurDAG, ST->getBasePtr(), DL, AS == MCS51::XData, IsGlobal);
    if (Addr && (AS == MCS51::XData || IsGlobal)) {
      if (ST->getMemoryVT() == MVT::i8)
        if (auto *C = dyn_cast<ConstantSDNode>(ST->getValue())) {
          SDValue Ops[] = {
              Addr,
              CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i8),
              ST->getChain()};
          SDNode *Res = CurDAG->getMachineNode(MCS51::STOREXABS8_IMM, DL,
                                               MVT::Other, Ops);
          CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res),
                                 {ST->getMemOperand()});
          ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
          CurDAG->RemoveDeadNode(N);
          return true;
        }
      if (ST->getMemoryVT() == MVT::i16)
        if (auto *C = dyn_cast<ConstantSDNode>(ST->getValue())) {
          SDValue Ops[] = {
              Addr,
              CurDAG->getTargetConstant(C->getZExtValue(), DL, MVT::i16),
              ST->getChain()};
          SDNode *Res = CurDAG->getMachineNode(MCS51::STOREXABS16_IMM, DL,
                                               MVT::Other, Ops);
          CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res),
                                 {ST->getMemOperand()});
          ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
          CurDAG->RemoveDeadNode(N);
          return true;
        }
      unsigned Opcode = ST->getMemoryVT() == MVT::i8
                            ? MCS51::STOREXABS8
                            : MCS51::STOREXABS16;
      SDValue Ops[] = {Addr, ST->getValue(), ST->getChain()};
      SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
    if (AS == MCS51::Default && !Addr) {
      unsigned Opcode = ST->getMemoryVT() == MVT::i8
                            ? MCS51::STOREX8
                            : MCS51::STOREX16;
      SDValue Ops[] = {ST->getBasePtr(), ST->getValue(), ST->getChain()};
      SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
      CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
      ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
      CurDAG->RemoveDeadNode(N);
      return true;
    }
  }
  if (AS != MCS51::IData && AS != MCS51::PData && AS != MCS51::XData)
    return false;
  unsigned Opcode;
  if (ST->getMemoryVT() == MVT::i8)
    Opcode = AS == MCS51::IData ? MCS51::STOREI8 :
             AS == MCS51::PData ? MCS51::STOREP8 : MCS51::STOREX8;
  else if (ST->getMemoryVT() == MVT::i16 && AS == MCS51::IData)
    Opcode = MCS51::STOREI16;
  else if (ST->getMemoryVT() == MVT::i16 && AS == MCS51::PData)
    Opcode = MCS51::STOREP16;
  else if (ST->getMemoryVT() == MVT::i16 && AS == MCS51::XData)
    Opcode = MCS51::STOREX16;
  else
    report_fatal_error(
        Twine("unsupported MCS-51 data memory store width: ") +
        Twine(ST->getMemoryVT().getSizeInBits()) + " bits in address space " +
        Twine(AS) + " in function '" + MF->getName() + "'");
  if (AS == MCS51::XData) {
    SDValue Ops[] = {ST->getBasePtr(), ST->getValue(), ST->getChain()};
    SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
    CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
    ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
    CurDAG->RemoveDeadNode(N);
    return true;
  }
  SDValue Ops[] = {ST->getBasePtr(), ST->getValue(), ST->getChain()};
  SDNode *Res = CurDAG->getMachineNode(Opcode, DL, MVT::Other, Ops);
  CurDAG->setNodeMemRefs(cast<MachineSDNode>(Res), {ST->getMemOperand()});
  ReplaceUses(SDValue(N, 0), SDValue(Res, 0));
  CurDAG->RemoveDeadNode(N);
  return true;
}

bool MCS51DAGToDAGISel::SelectInlineAsmMemoryOperand(
    const SDValue &Op, InlineAsm::ConstraintCode ConstraintCode,
    std::vector<SDValue> &OutOps) {
  if (ConstraintCode != InlineAsm::ConstraintCode::m ||
      Op.getValueType() != MVT::i16)
    return true;
  OutOps.push_back(Op);
  return false;
}

class MCS51DAGToDAGISelLegacy final : public SelectionDAGISelLegacy {
public:
  static char ID;
  MCS51DAGToDAGISelLegacy(MCS51TargetMachine &TM, CodeGenOptLevel OL)
      : SelectionDAGISelLegacy(
            ID, std::make_unique<MCS51DAGToDAGISel>(TM, OL)) {}
};
} // namespace

#define GET_DAGISEL_BODY MCS51DAGToDAGISel
#include "MCS51GenDAGISel.inc"

char MCS51DAGToDAGISelLegacy::ID = 0;

INITIALIZE_PASS(MCS51DAGToDAGISelLegacy, "mcs51-isel",
                "MCS-51 DAG->DAG Instruction Selection", false, false)

FunctionPass *llvm::createMCS51ISelDag(MCS51TargetMachine &TM,
                                       CodeGenOptLevel OL) {
  return new MCS51DAGToDAGISelLegacy(TM, OL);
}
