#include "MCS51.h"
#include "MCS51Banking.h"
#include "MCTargetDesc/MCS51InstPrinter.h"
#include "MCTargetDesc/MCS51MCTargetDesc.h"
#include "TargetInfo/MCS51TargetInfo.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/CodeGen/AsmPrinter.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineJumpTableInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCSectionELF.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include <initializer_list>
#include "llvm/Support/Casting.h"

using namespace llvm;

namespace {
static bool isMCS51LongCallOpcode(unsigned Opcode) {
  return Opcode == MCS51::LCALL || Opcode == MCS51::OUTLINE_CALL;
}

static bool isMCS51IndirectCallOpcode(unsigned Opcode) {
  return Opcode == MCS51::ICALL;
}

static bool isAutoBankFunction(const Function &F, StringRef CPU,
                               bool FunctionSections) {
  if (isMCS51IARModule(*F.getParent()) && F.hasSection() &&
      F.getSection().starts_with(".text.__mcs51_"))
    return false;
  return isMCS51AutoBankFunction(F, CPU, FunctionSections);
}

class MCS51AsmPrinter final : public AsmPrinter {
public:
  MCS51AsmPrinter(TargetMachine &TM, std::unique_ptr<MCStreamer> Streamer)
      : AsmPrinter(TM, std::move(Streamer), ID) {}
  static char ID;

  StringRef getPassName() const override { return "MCS-51 Assembly Printer"; }

  void emitJumpTableInfo() override {
    const MachineJumpTableInfo *MJTI = MF->getJumpTableInfo();
    if (!MJTI)
      return;

    const auto &JumpTables = MJTI->getJumpTables();
    for (unsigned JTI = 0; JTI < JumpTables.size(); ++JTI) {
      if (JumpTables[JTI].MBBs.empty())
        continue;
      OutStreamer->emitLabel(GetJTISymbol(JTI));
      for (const MachineBasicBlock *MBB : JumpTables[JTI].MBBs)
        OutStreamer->emitValue(
            MCSymbolRefExpr::create(MBB->getSymbol(), OutContext), 2);
    }
  }

  bool PrintAsmOperand(const MachineInstr *MI, unsigned OpNo,
                       const char *ExtraCode, raw_ostream &OS) override {
    if (!AsmPrinter::PrintAsmOperand(MI, OpNo, ExtraCode, OS))
      return false;
    if (ExtraCode && ExtraCode[0])
      return true;

    const MachineOperand &MO = MI->getOperand(OpNo);
    if (MO.isReg()) {
      OS << MCS51InstPrinter::getRegisterName(MO.getReg());
      return false;
    }
    if (MO.isImm()) {
      OS << MO.getImm();
      return false;
    }
    if (MO.isGlobal()) {
      PrintSymbolOperand(MO, OS);
      return false;
    }
    if (MO.isMBB()) {
      OS << *MO.getMBB()->getSymbol();
      return false;
    }
    return true;
  }

  bool PrintAsmMemoryOperand(const MachineInstr *MI, unsigned OpNo,
                             const char *ExtraCode,
                             raw_ostream &OS) override {
    if (ExtraCode && ExtraCode[0])
      return true;
    const MachineOperand &MO = MI->getOperand(OpNo);
    if (!MO.isReg() ||
        (MO.getReg() != MCS51::R0 && MO.getReg() != MCS51::R1 &&
         MO.getReg() != MCS51::DPTR))
      return true;
    OS << '@' << MCS51InstPrinter::getRegisterName(MO.getReg());
    return false;
  }

  void emitFunctionEntryLabel() override {
    const Function &F = MF->getFunction();
    if (F.hasFnAttribute("interrupt") &&
        TM.getTargetCPU().equals_insensitive("cc2530") &&
        TM.Options.FunctionSections) {
      SmallString<64> SectionName(".mcs51.common.");
      SectionName.append(F.getName());
      MCSection *Section = OutContext.getELFSection(
          SectionName, ELF::SHT_PROGBITS,
          ELF::SHF_ALLOC | ELF::SHF_EXECINSTR);
      MF->setSection(Section);
      OutStreamer->switchSection(Section);
    }
    AsmPrinter::emitFunctionEntryLabel();
  }

  const MCExpr *lowerConstant(const Constant *CV, const Constant *BaseCV,
                              uint64_t Offset) override {
    if (const auto *F = dyn_cast<Function>(CV)) {
      unsigned Bank = F->hasSection() ? getMCS51CodeBank(F->getSection()) : 0;
      bool AutoBank = isAutoBankFunction(*F, TM.getTargetCPU(),
                                         TM.Options.FunctionSections);
      // Offset is the position of CV inside the initializer BaseCV, not an
      // addend: every element refers to the start of the trampoline.
      if (Bank || AutoBank) {
        if (F->isDeclaration() && isMCS51IARModule(*F->getParent()) &&
            TM.getTargetCPU().equals_insensitive("cc2530"))
          PendingExternalBankCallThunks.insert(F->getName());
        return MCSymbolRefExpr::create(getBankThunkSymbol(*F), OutContext);
      }
    }
    return AsmPrinter::lowerConstant(CV, BaseCV, Offset);
  }

  void emitFunctionBodyEnd() override {
    const Function &F = MF->getFunction();
    unsigned Bank = F.hasSection() ? getMCS51CodeBank(F.getSection()) : 0;
    bool AutoBank = isAutoBankFunction(F, TM.getTargetCPU(),
                                       TM.Options.FunctionSections);
    if (F.hasFnAttribute("interrupt")) {
      if (Bank || AutoBank)
        report_fatal_error(
            "MCS-51 interrupt handlers must reside in common flash");
      StringRef Vector = F.getFnAttribute("interrupt").getValueAsString();
      unsigned Number = 0;
      if (Vector.getAsInteger(10, Number) || Number > 17)
        report_fatal_error("invalid MCS-51 interrupt vector number");

      MCSection *SavedSection = OutStreamer->getCurrentSectionOnly();
      SmallString<32> SectionName;
      raw_svector_ostream(SectionName) << ".mcs51.vector." << Number;
      MCSection *VectorSection = OutContext.getELFSection(
          SectionName, ELF::SHT_PROGBITS,
          ELF::SHF_ALLOC | ELF::SHF_EXECINSTR);
      OutStreamer->switchSection(VectorSection);
      MCInst Jump;
      Jump.setOpcode(MCS51::LJMP);
      Jump.addOperand(MCOperand::createExpr(
          MCSymbolRefExpr::create(getSymbol(&F), OutContext)));
      EmitToStreamer(*OutStreamer, Jump);
      OutStreamer->switchSection(SavedSection);
    }

    bool HasIndirectCall = false;
    for (const MachineBasicBlock &MBB : *MF)
      for (const MachineInstr &MI : MBB)
        HasIndirectCall |= isMCS51IndirectCallOpcode(MI.getOpcode());
    if (HasIndirectCall) {
      OutStreamer->emitLabel(getIndirectCallThunkSymbol(F));
      emitIndirectCallThunk();
    }

    if (TM.getTargetCPU().equals_insensitive("cc2530"))
      emitExternalBankCallThunks();

    if (!Bank && !AutoBank)
      return;

    MCSection *SavedSection = OutStreamer->getCurrentSectionOnly();
    // Fixed objects are incoming stack arguments (or the varargs anchor),
    // addressed below the trampoline frame. Without them, entry through the
    // trampoline is indistinguishable from a direct call made under the same
    // FMAP, so the ".direct." marker lets the linker bypass the trampoline for
    // calls from the callee's own bank.
    const MachineFrameInfo &Frame = MF->getFrameInfo();
    bool DirectEntrySafe = AutoBank && !F.isVarArg() &&
                           !F.hasFnAttribute(Attribute::Naked) &&
                           !Frame.isFrameAddressTaken() &&
                           !Frame.isReturnAddressTaken() &&
                           Frame.getNumFixedObjects() == 0;
    // Inline assembly can inspect SP or its return address without creating a
    // fixed frame object. Preserve the trampoline for such functions.
    if (DirectEntrySafe)
      for (const MachineBasicBlock &MBB : *MF)
        for (const MachineInstr &MI : MBB)
          if (MI.isInlineAsm())
            DirectEntrySafe = false;
    // ".stack." tells the linker that an explicit-bank callee reads its
    // arguments below the trampoline frame, so every call must go through it.
    bool ReadsBelowFrame = isMCS51IARModule(*F.getParent()) &&
                           (F.isVarArg() || Frame.getNumFixedObjects() != 0);
    SmallString<48> ThunkSectionName;
    raw_svector_ostream(ThunkSectionName)
        << (AutoBank ? (DirectEntrySafe ? ".text.autobankthunks.direct."
                                        : ".text.autobankthunks.")
            : ReadsBelowFrame ? ".text.bankthunks.stack."
                              : ".text.bankthunks.")
        << MF->getFunctionNumber();
    MCSection *ThunkSection =
        OutContext.getELFSection(ThunkSectionName, ELF::SHT_PROGBITS,
                                 ELF::SHF_ALLOC | ELF::SHF_EXECINSTR);
    OutStreamer->switchSection(ThunkSection);

    MCSymbol *Thunk = OutContext.getOrCreateSymbol(
        getMCS51BankThunkName(getSymbol(&F)->getName()));
    MCSymbolAttr ThunkBinding = F.hasLocalLinkage()
                                    ? MCSA_Local
                                    : F.isWeakForLinker() ? MCSA_Weak
                                                          : MCSA_Global;
    OutStreamer->emitSymbolAttribute(Thunk, ThunkBinding);
    OutStreamer->emitLabel(Thunk);
    emitBankThunkInstruction(MCS51::PUSH_DIRECT, {0x9f});
    if (AutoBank) {
      MCInst SelectBank;
      SelectBank.setOpcode(MCS51::MOV_DIRECT_IMM);
      SelectBank.addOperand(MCOperand::createImm(0x9f));
      SelectBank.addOperand(MCOperand::createExpr(
          MCSymbolRefExpr::create(getSymbol(&F), OutContext)));
      EmitToStreamer(*OutStreamer, SelectBank);
    } else {
      emitBankThunkInstruction(MCS51::MOV_DIRECT_IMM, {0x9f, Bank});
    }
    MCInst Call;
    Call.setOpcode(MCS51::LCALL);
    Call.addOperand(MCOperand::createExpr(
        MCSymbolRefExpr::create(getSymbol(&F), OutContext)));
    EmitToStreamer(*OutStreamer, Call);
    emitBankThunkInstruction(MCS51::POP_DIRECT, {0x9f});
    emitBankThunkInstruction(MCS51::RET, {});
    OutStreamer->switchSection(SavedSection);
  }

  // Set when a callee-saved restore routine was reached with LJMP, so that the
  // RET that follows it is not emitted.
  bool SkipNextReturn = false;

  void emitInstruction(const MachineInstr *MI) override {
    if (SkipNextReturn) {
      SkipNextReturn = false;
      assert(MI->getOpcode() == MCS51::RET || MI->getOpcode() == MCS51::RET_NOA);
      return;
    }
    if (MI->getOpcode() == MCS51::BR_JT) {
      const TargetRegisterInfo *TRI = MF->getSubtarget().getRegisterInfo();
      const MachineOperand &IndexOperand = MI->getOperand(0);
      Register IndexLo = TRI->getSubReg(IndexOperand.getReg(), MCS51::sub_lo);
      auto Emit = [&](unsigned Opcode, ArrayRef<MCOperand> Operands) {
        MCInst Inst;
        Inst.setOpcode(Opcode);
        for (const MCOperand &Operand : Operands)
          Inst.addOperand(Operand);
        EmitToStreamer(*OutStreamer, Inst);
      };

      Emit(MCS51::MOV_DPTR_IMM,
           {MCOperand::createReg(MCS51::DPTR),
            MCOperand::createExpr(MCSymbolRefExpr::create(
                GetJTISymbol(MI->getOperand(1).getIndex()), OutContext))});
      if (IndexLo >= MCS51::R0 && IndexLo <= MCS51::R7)
        Emit(MCS51::MOV_A_RN, {MCOperand::createReg(IndexLo)});
      else
        Emit(MCS51::MOV_A_DIRECT,
             {MCOperand::createReg(MCS51::A),
              MCOperand::createImm(TRI->getEncodingValue(IndexLo))});
      Emit(MCS51::MOV_DIRECT_IMM,
           {MCOperand::createImm(0xF0), MCOperand::createImm(2)});
      Emit(MCS51::MUL_AB, {});
      Emit(MCS51::MOV_RN_A, {MCOperand::createReg(MCS51::R7)});
      Emit(MCS51::MOV_A_DPH, {MCOperand::createReg(MCS51::A)});
      Emit(MCS51::ADD_A_DIRECT,
           {MCOperand::createReg(MCS51::A), MCOperand::createImm(0xF0)});
      Emit(MCS51::MOV_DPH_A, {});
      Emit(MCS51::MOV_A_RN, {MCOperand::createReg(MCS51::R7)});
      Emit(MCS51::MOVC_ADPTR, {});
      Emit(MCS51::MOV_RN_A, {MCOperand::createReg(MCS51::R6)});
      Emit(MCS51::MOV_A_RN, {MCOperand::createReg(MCS51::R7)});
      Emit(MCS51::INC_A, {});
      Emit(MCS51::MOVC_ADPTR, {});
      Emit(MCS51::MOV_DPH_A, {});
      Emit(MCS51::MOV_DPL_RN, {MCOperand::createReg(MCS51::R6)});
      Emit(MCS51::CLR_A, {});
      Emit(MCS51::JMP_ADPTR, {});
      return;
    }
    switch (MI->getOpcode()) {
    case MCS51::CSR_SAVE:
    case MCS51::CSR_RESTORE:
    case MCS51::CSR_SAVE_IAR:
    case MCS51::CSR_RESTORE_IAR: {
      bool IsIARHelper = MI->getOpcode() == MCS51::CSR_SAVE_IAR ||
                         MI->getOpcode() == MCS51::CSR_RESTORE_IAR;
      bool IsSave = MI->getOpcode() == MCS51::CSR_SAVE ||
                    MI->getOpcode() == MCS51::CSR_SAVE_IAR;
      // A restore that is followed by RET jumps to a routine that pops the
      // registers and returns itself.
      bool IsReturn = false;
      if (!IsSave) {
        auto Next = std::next(MI->getIterator());
        IsReturn = Next != MI->getParent()->end() &&
                   (Next->getOpcode() == MCS51::RET ||
                    Next->getOpcode() == MCS51::RET_NOA);
      }
      const char *GroupName = "r";
      switch (MI->getOperand(0).getImm()) {
      case 1: GroupName = "r67_"; break;
      case 2: GroupName = "im"; break;
      case 3: GroupName = "im0_"; break;
      }
      SmallString<32> Name;
      raw_svector_ostream(Name)
          << (IsSave ? "__mcs51_save_"
                     : IsReturn && !IsIARHelper ? "__mcs51_return_"
                                                : "__mcs51_restore_")
          << (IsIARHelper ? "iar_" : "") << GroupName
          << MI->getOperand(1).getImm();
      MCInst Inst;
      Inst.setOpcode(IsReturn ? MCS51::LJMP : MCS51::LCALL);
      SkipNextReturn = IsReturn;
      Inst.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
          OutContext.getOrCreateSymbol(Name), OutContext)));
      EmitToStreamer(*OutStreamer, Inst);
      return;
    }
    case MCS51::SHL16_LOOP:
    case MCS51::SRL16_LOOP:
    case MCS51::SRA16_LOOP:
    case MCS51::SHL32_LOOP:
    case MCS51::SRL32_LOOP:
    case MCS51::SRA32_LOOP:
    case MCS51::SHL8_LOOP:
    case MCS51::SRL8_LOOP:
    case MCS51::SRA8_LOOP: {
      auto Emit = [&](unsigned Opcode, ArrayRef<MCOperand> Operands) {
        MCInst Inst;
        Inst.setOpcode(Opcode);
        for (const MCOperand &Operand : Operands)
          Inst.addOperand(Operand);
        EmitToStreamer(*OutStreamer, Inst);
      };
      const TargetRegisterInfo *TRI = MF->getSubtarget().getRegisterInfo();
      unsigned Opcode = MI->getOpcode();
      bool IsLong = Opcode == MCS51::SHL32_LOOP || Opcode == MCS51::SRL32_LOOP ||
                    Opcode == MCS51::SRA32_LOOP;
      bool IsWord = Opcode == MCS51::SHL16_LOOP || Opcode == MCS51::SRL16_LOOP ||
                    Opcode == MCS51::SRA16_LOOP;
      bool IsLeft = Opcode == MCS51::SHL16_LOOP || Opcode == MCS51::SHL8_LOOP ||
                    Opcode == MCS51::SHL32_LOOP;
      bool IsArithmetic = Opcode == MCS51::SRA16_LOOP ||
                          Opcode == MCS51::SRA8_LOOP ||
                          Opcode == MCS51::SRA32_LOOP;
      // The bytes of the value from least to most significant.
      SmallVector<int64_t, 4> Bytes;
      Register Count;
      auto AddPair = [&](Register Pair) {
        Bytes.push_back(
            TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_lo)));
        Bytes.push_back(
            TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_hi)));
      };
      if (IsLong) {
        AddPair(MI->getOperand(0).getReg());
        AddPair(MI->getOperand(1).getReg());
        Count = MI->getOperand(2).getReg();
      } else if (IsWord) {
        AddPair(MI->getOperand(0).getReg());
        Count = MI->getOperand(1).getReg();
      } else {
        Bytes.push_back(TRI->getEncodingValue(MI->getOperand(0).getReg()));
        Count = MI->getOperand(1).getReg();
      }
      MCSymbol *Loop = OutContext.createTempSymbol("mcs51_shift_loop", true);
      auto Mov = [&](int64_t Address) {
        Emit(MCS51::MOV_A_DIRECT,
             {MCOperand::createReg(MCS51::A), MCOperand::createImm(Address)});
      };
      auto Store = [&](int64_t Address) {
        Emit(MCS51::MOV_DIRECT_A, {MCOperand::createImm(Address)});
      };
      OutStreamer->emitLabel(Loop);
      if (IsLeft) {
        Emit(MCS51::CLR_C, {});
        for (int64_t Address : Bytes) {
          Mov(Address);
          Emit(MCS51::RLC_A, {});
          Store(Address);
        }
      } else {
        bool First = true;
        for (int64_t Address : llvm::reverse(Bytes)) {
          Mov(Address);
          if (First) {
            if (IsArithmetic)
              Emit(MCS51::MOV_C_BIT, {MCOperand::createImm(0xE7)});
            else
              Emit(MCS51::CLR_C, {});
            First = false;
          }
          Emit(MCS51::RRC_A, {});
          Store(Address);
        }
      }
      Emit(MCS51::DJNZ_RN,
           {MCOperand::createReg(Count), MCOperand::createReg(Count),
            MCOperand::createExpr(MCSymbolRefExpr::create(Loop, OutContext))});
      return;
    }
    default:
      break;
    }

    if (MI->getOpcode() == MCS51::BSWAP16) {
      const TargetRegisterInfo *TRI = MF->getSubtarget().getRegisterInfo();
      Register Pair = MI->getOperand(0).getReg();
      int64_t Lo = TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_lo));
      int64_t Hi = TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_hi));
      auto Emit = [&](unsigned Opcode, ArrayRef<MCOperand> Operands) {
        MCInst Inst;
        Inst.setOpcode(Opcode);
        for (const MCOperand &Operand : Operands)
          Inst.addOperand(Operand);
        EmitToStreamer(*OutStreamer, Inst);
      };
      Emit(MCS51::MOV_A_DIRECT,
           {MCOperand::createReg(MCS51::A), MCOperand::createImm(Lo)});
      Emit(MCS51::XCH_A_DIRECT,
           {MCOperand::createReg(MCS51::A), MCOperand::createImm(Hi)});
      Emit(MCS51::MOV_DIRECT_A, {MCOperand::createImm(Lo)});
      return;
    }
    if (MI->getOpcode() == MCS51::INC16 || MI->getOpcode() == MCS51::DEC16) {
      // Expanded over the direct addresses of the pair's two bytes.
      auto Emit = [&](unsigned Opcode, ArrayRef<MCOperand> Operands) {
        MCInst Inst;
        Inst.setOpcode(Opcode);
        for (const MCOperand &Operand : Operands)
          Inst.addOperand(Operand);
        EmitToStreamer(*OutStreamer, Inst);
      };
      const TargetRegisterInfo *TRI = MF->getSubtarget().getRegisterInfo();
      Register Pair = MI->getOperand(0).getReg();
      int64_t Lo = TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_lo));
      int64_t Hi = TRI->getEncodingValue(TRI->getSubReg(Pair, MCS51::sub_hi));
      bool IsInc = MI->getOpcode() == MCS51::INC16;
      MCSymbol *Skip = OutContext.createTempSymbol("mcs51_word_skip", true);
      Emit(IsInc ? MCS51::INC_DIRECT : MCS51::DEC_DIRECT,
           {MCOperand::createImm(Lo)});
      Emit(MCS51::MOV_A_DIRECT,
           {MCOperand::createReg(MCS51::A), MCOperand::createImm(Lo)});
      if (IsInc)
        Emit(MCS51::JNZ,
             {MCOperand::createExpr(MCSymbolRefExpr::create(Skip, OutContext))});
      else
        Emit(MCS51::CJNE_A_IMM,
             {MCOperand::createImm(0xFF),
              MCOperand::createExpr(MCSymbolRefExpr::create(Skip, OutContext))});
      Emit(IsInc ? MCS51::INC_DIRECT : MCS51::DEC_DIRECT,
           {MCOperand::createImm(Hi)});
      OutStreamer->emitLabel(Skip);
      return;
    }

    if (isMCS51IndirectCallOpcode(MI->getOpcode())) {
      MCInst Call;
      Call.setOpcode(MCS51::LCALL);
      Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
          getIndirectCallThunkSymbol(MF->getFunction()), OutContext)));
      EmitToStreamer(*OutStreamer, Call);
      return;
    }

    if (isMCS51LongCallOpcode(MI->getOpcode()) &&
        TM.getTargetCPU().equals_insensitive("cc2530")) {
      for (const MachineOperand &MO : MI->operands())
        if (MO.isSymbol()) {
          StringRef TargetName = MO.getSymbolName();
          if (TargetName.starts_with("__mcs51_bankcall_")) {
            MCInst Call;
            Call.setOpcode(MCS51::LCALL);
            Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
                GetExternalSymbolSymbol(TargetName), OutContext)));
            EmitToStreamer(*OutStreamer, Call);
            return;
          }
          const Function *Target = MF->getFunction().getParent()->getFunction(
              TargetName);
          bool IsDirectCall = isMCS51LongCallOpcode(MI->getOpcode());
          unsigned TargetBank =
              Target ? getMCS51CodeBank(Target->getSection()) : 0;
          unsigned CallerBank = MF->getFunction().hasSection()
                                    ? getMCS51CodeBank(
                                          MF->getFunction().getSection())
                                    : 0;
          bool TargetAutoBank =
              Target && isAutoBankFunction(*Target, TM.getTargetCPU(),
                                           TM.Options.FunctionSections);
          // With -mabi=iar the linker decides whether a direct call needs
          // the trampoline; otherwise the compiler calls it for every defined
          // banked function.
          bool IAR = isMCS51IARModule(*MF->getFunction().getParent());
          bool NeedsThunk =
              IAR ? Target && ((TargetBank && (!IsDirectCall ||
                                               TargetBank != CallerBank)) ||
                               (TargetAutoBank && !IsDirectCall))
                  : Target && !Target->isDeclaration() &&
                        (TargetBank || TargetAutoBank);
          if (NeedsThunk) {
            MCInst Call;
            Call.setOpcode(MCS51::LCALL);
            Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
                getBankThunkSymbol(*Target), OutContext)));
            EmitToStreamer(*OutStreamer, Call);
            return;
          }
          if (Target && (IAR || !Target->isDeclaration()))
            break;
          // Runtime support is kept in common flash. External calls to it do
          // not need the fallback bank-call thunk used for unknown user code.
          if (TargetName.starts_with("__mcs51_")) {
            MCInst Call;
            Call.setOpcode(MCS51::LCALL);
            Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
                GetExternalSymbolSymbol(TargetName), OutContext)));
            EmitToStreamer(*OutStreamer, Call);
            return;
          }
          MCInst Call;
          Call.setOpcode(MCS51::LCALL);
          Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
              getExternalBankCallThunkSymbol(TargetName),
              OutContext)));
          EmitToStreamer(*OutStreamer, Call);
          return;
        }
    }

    MCInst Inst;
    Inst.setOpcode(isMCS51LongCallOpcode(MI->getOpcode()) ? MCS51::LCALL
                                                          : MI->getOpcode());
    for (const MachineOperand &MO : MI->operands()) {
      if (MO.isReg())
        Inst.addOperand(MCOperand::createReg(MO.getReg()));
      else if (MO.isImm())
        Inst.addOperand(MCOperand::createImm(MO.getImm()));
      else if (MO.isMBB())
        Inst.addOperand(MCOperand::createExpr(
            MCSymbolRefExpr::create(MO.getMBB()->getSymbol(), OutContext)));
      else if (MO.isGlobal()) {
        const GlobalValue *GV = MO.getGlobal();
        MCSymbol *Symbol = getSymbol(GV);
        if (const auto *Target = dyn_cast<Function>(GV)) {
          unsigned TargetBank = Target->hasSection()
                                    ? getMCS51CodeBank(Target->getSection())
                                    : 0;
          bool TargetAutoBank =
              isAutoBankFunction(*Target, TM.getTargetCPU(),
                                 TM.Options.FunctionSections);
          bool IsDirectCall = isMCS51LongCallOpcode(MI->getOpcode());
          bool LinkerPicksThunk =
              IsDirectCall &&
              isMCS51IARModule(*MF->getFunction().getParent());
          unsigned CallerBank = MF->getFunction().hasSection()
                                    ? getMCS51CodeBank(
                                          MF->getFunction().getSection())
                                    : 0;
          // A banked function's 16-bit code address is shared by every bank.
          // Use its common-area trampoline whenever the address escapes as a
          // value. Direct calls within the same bank still target the body.
          if ((TargetBank && (!IsDirectCall || TargetBank != CallerBank)) ||
              (TargetAutoBank && !LinkerPicksThunk))
            Symbol = getBankThunkSymbol(*Target);
          else if (Target->isDeclaration() &&
                   TM.getTargetCPU().equals_insensitive("cc2530") &&
                   !Target->getName().starts_with("__mcs51_") &&
                   !LinkerPicksThunk)
            Symbol = getExternalBankCallThunkSymbol(Target->getName());
        }
        const MCExpr *Expr = MCSymbolRefExpr::create(Symbol, OutContext);
        if (MO.getOffset())
          Expr = MCBinaryExpr::createAdd(
              Expr, MCConstantExpr::create(MO.getOffset(), OutContext),
              OutContext);
        Inst.addOperand(MCOperand::createExpr(Expr));
      } else if (MO.isSymbol()) {
        const MCExpr *Expr = MCSymbolRefExpr::create(
            GetExternalSymbolSymbol(MO.getSymbolName()), OutContext);
        if (MO.getOffset())
          Expr = MCBinaryExpr::createAdd(
              Expr, MCConstantExpr::create(MO.getOffset(), OutContext),
              OutContext);
        Inst.addOperand(MCOperand::createExpr(Expr));
      } else
        report_fatal_error("unsupported MCS-51 machine operand in AsmPrinter");
    }
    EmitToStreamer(*OutStreamer, Inst);
  }

private:
  MCSymbol *getBankThunkSymbol(const Function &F) {
    return OutContext.getOrCreateSymbol(
        getMCS51BankThunkName(getSymbol(&F)->getName()));
  }

  MCSymbol *getIndirectCallThunkSymbol(const Function &F) {
    SmallString<64> Name(".L");
    Name.append(getSymbol(&F)->getName());
    Name.append(".mcs51.icall");
    return OutContext.getOrCreateSymbol(Name);
  }

  MCSymbol *getExternalBankCallThunkSymbol(StringRef TargetName) {
    return OutContext.getOrCreateSymbol(getMCS51BankThunkName(TargetName));
  }

  void collectExternalFunctionPointers(const Constant *CV) {
    if (const auto *F = dyn_cast<Function>(CV)) {
      unsigned Bank = F->hasSection() ? getMCS51CodeBank(F->getSection()) : 0;
      bool AutoBank = isAutoBankFunction(*F, TM.getTargetCPU(),
                                         TM.Options.FunctionSections);
      if (F->isDeclaration() && !F->getName().starts_with("__mcs51_") &&
          (Bank || AutoBank))
        PendingExternalBankCallThunks.insert(F->getName());
      return;
    }
    for (const Value *Operand : CV->operand_values())
      if (const auto *Nested = dyn_cast<Constant>(Operand))
        collectExternalFunctionPointers(Nested);
  }

  void emitExternalBankCallThunks() {
    SmallVector<StringRef, 4> Targets;
    if (!isMCS51IARModule(*MF->getFunction().getParent()))
      collectExternalThunkTargets(Targets);
    else
      collectIARExternalThunkTargets(Targets);
    emitExternalBankCallThunks(Targets);
  }

  // External functions that this function calls directly.
  void collectExternalThunkTargets(SmallVectorImpl<StringRef> &Targets) {
    for (const MachineBasicBlock &MBB : *MF)
      for (const MachineInstr &MI : MBB) {
        if (!isMCS51LongCallOpcode(MI.getOpcode()))
          continue;
        for (const MachineOperand &MO : MI.operands()) {
          StringRef TargetName;
          const Function *Target = nullptr;
          if (MO.isSymbol()) {
            TargetName = MO.getSymbolName();
            if (TargetName.starts_with("__mcs51_bankcall_"))
              continue;
            Target =
                MF->getFunction().getParent()->getFunction(TargetName);
          } else if (MO.isGlobal()) {
            const GlobalValue *GV = MO.getGlobal();
            TargetName = GV->getName();
            Target = dyn_cast<Function>(GV);
          } else {
            continue;
          }
          if (TargetName.starts_with("__mcs51_"))
            continue;
          // Definitions emit their own strong trampoline (when banked) or
          // can be called directly. Only declarations and unresolved symbols
          // need a weak caller-side fallback.
          if (Target && !Target->isDeclaration())
            continue;
          if (!ExternalBankCallThunks.contains(TargetName) &&
              !is_contained(Targets, TargetName))
            Targets.push_back(TargetName);
        }
      }
  }

  // With -mabi=iar, also external functions whose address is taken.
  void collectIARExternalThunkTargets(SmallVectorImpl<StringRef> &Targets) {
    for (const GlobalVariable &GV : MF->getFunction().getParent()->globals())
      if (GV.hasInitializer())
        collectExternalFunctionPointers(GV.getInitializer());
    for (const auto &Target : PendingExternalBankCallThunks)
      if (!ExternalBankCallThunks.contains(Target.getKey()))
        Targets.push_back(Target.getKey());
    for (const MachineBasicBlock &MBB : *MF)
      for (const MachineInstr &MI : MBB) {
        StringRef TargetName;
        const Function *Target = nullptr;
        for (const MachineOperand &MO : MI.operands()) {
          if (MO.isSymbol() && isMCS51LongCallOpcode(MI.getOpcode())) {
            TargetName = MO.getSymbolName();
            if (TargetName.starts_with("__mcs51_bankcall_"))
              break;
            Target = MF->getFunction().getParent()->getFunction(TargetName);
          } else if (MO.isGlobal() &&
                     (!isMCS51LongCallOpcode(MI.getOpcode()) ||
                      TargetName.empty())) {
            const GlobalValue *GV = MO.getGlobal();
            Target = dyn_cast<Function>(GV);
            if (Target)
              TargetName = Target->getName();
          } else {
            continue;
          }
          if (!TargetName.empty())
            break;
        }
        if (TargetName.empty() || TargetName.starts_with("__mcs51_bankcall_"))
          continue;
        if (TargetName.starts_with("__mcs51_"))
          continue;
        // Definitions emit their own strong trampoline (when banked) or
        // can be called directly. Only declarations and unresolved symbols
        // need a weak caller-side fallback.
        if (Target && !Target->isDeclaration())
          continue;
        if (!ExternalBankCallThunks.contains(TargetName) &&
            !is_contained(Targets, TargetName))
          Targets.push_back(TargetName);
      }
  }

  void emitExternalBankCallThunks(ArrayRef<StringRef> Targets) {
    if (Targets.empty())
      return;

    MCSection *SavedSection = OutStreamer->getCurrentSectionOnly();
    SmallString<48> ThunkSectionName;
    raw_svector_ostream(ThunkSectionName)
        << ".text.autobankthunks.external." << MF->getFunctionNumber();
    MCSection *ThunkSection = OutContext.getELFSection(
        ThunkSectionName, ELF::SHT_PROGBITS,
        ELF::SHF_ALLOC | ELF::SHF_EXECINSTR);
    OutStreamer->switchSection(ThunkSection);
    for (StringRef TargetName : Targets) {
      ExternalBankCallThunks.insert(TargetName);
      MCSymbol *Thunk = getExternalBankCallThunkSymbol(TargetName);
      OutStreamer->emitSymbolAttribute(Thunk, MCSA_Weak);
      OutStreamer->emitLabel(
          Thunk);
      emitBankThunkInstruction(MCS51::PUSH_DIRECT, {0x9f});
      MCInst SelectBank;
      SelectBank.setOpcode(MCS51::MOV_DIRECT_IMM);
      SelectBank.addOperand(MCOperand::createImm(0x9f));
      SelectBank.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
          GetExternalSymbolSymbol(TargetName), OutContext)));
      EmitToStreamer(*OutStreamer, SelectBank);
      MCInst Call;
      Call.setOpcode(MCS51::LCALL);
      Call.addOperand(MCOperand::createExpr(MCSymbolRefExpr::create(
          GetExternalSymbolSymbol(TargetName), OutContext)));
      EmitToStreamer(*OutStreamer, Call);
      emitBankThunkInstruction(MCS51::POP_DIRECT, {0x9f});
      emitBankThunkInstruction(MCS51::RET, {});
    }
    OutStreamer->switchSection(SavedSection);
  }

  StringSet<> ExternalBankCallThunks;
  StringSet<> PendingExternalBankCallThunks;

  void emitThunkInstruction(unsigned Opcode,
                            std::initializer_list<MCOperand> Operands) {
    MCInst Inst;
    Inst.setOpcode(Opcode);
    for (const MCOperand &Operand : Operands)
      Inst.addOperand(Operand);
    EmitToStreamer(*OutStreamer, Inst);
  }

  void emitIndirectCallThunk() {
    // The caller already has the target in DPTR. LCALL pushes the ordinary
    // return address, and the indirect callee's RET returns directly to it.
    // DPTR survives LCALL and remains available for the tail transfer.
    emitThunkInstruction(MCS51::CLR_A, {});
    emitThunkInstruction(MCS51::JMP_ADPTR, {});
  }

  void emitBankThunkInstruction(unsigned Opcode,
                               ArrayRef<int64_t> Immediates) {
    MCInst Inst;
    Inst.setOpcode(Opcode);
    for (int64_t Imm : Immediates)
      Inst.addOperand(MCOperand::createImm(Imm));
    EmitToStreamer(*OutStreamer, Inst);
  }
};
} // namespace

char MCS51AsmPrinter::ID = 0;

INITIALIZE_PASS(MCS51AsmPrinter, "mcs51-asm-printer", "MCS-51 Assembly Printer",
                false, false)

extern "C" LLVM_ABI LLVM_EXTERNAL_VISIBILITY void
LLVMInitializeMCS51AsmPrinter() {
  RegisterAsmPrinter<MCS51AsmPrinter> X(getTheMCS51Target());
}
