// Recovers functions Ghidra's auto-analysis missed in FGUY.exe:
// a 4-byte value in a non-code block that points into .text at a spot that is not inside a
// function (vtable slots, callback tables, exception-cleanup tables) becomes a function entry,
// but only if the spot looks like a function start. Data values can look like code addresses by
// accident (wide-character text such as 0x00560065, round numbers such as 0x00570000), and a
// junk function there blocks the real code around it. A start is accepted when the code just
// before it ends a function: int3/nop padding, ret, ret N, or an unconditional jump.
// Also adds the two 4-entry switch tables at 0x5bde9c / 0x5bdf08 as flow references.
// args: [reject list file]
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.data.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.io.*;
import java.util.*;

public class RecoverFuncs extends GhidraScript {
    Memory mem; Listing listing; MemoryBlock text;

    int b(Address t, int back) throws Exception {
        Address a = t.subtract(back);
        return text.contains(a) ? mem.getByte(a) & 0xff : -1;
    }

    boolean plausibleStart(Address t) throws Exception {
        if (!text.contains(t.subtract(1))) return true;                 // first byte of .text
        int p1 = b(t, 1);
        if (p1 == 0xCC || p1 == 0x90 || p1 == 0xC3) return true;        // padding, ret
        if (b(t, 3) == 0xC2) return true;                               // ret imm16
        if (b(t, 5) == 0xE9) return true;                               // jmp rel32
        if (b(t, 2) == 0xEB) return true;                               // jmp rel8
        if (b(t, 6) == 0xFF && b(t, 5) == 0x25) return true;            // jmp [mem]
        if (text.contains(t.subtract(4))) {                             // end of a switch table in .text
            long prev4 = mem.getInt(t.subtract(4)) & 0xffffffffL;
            if (text.contains(toAddr(prev4))) return true;
        }
        Instruction prev = listing.getInstructionContaining(t.subtract(1));
        if (prev != null && prev.getMaxAddress().equals(t.subtract(1))) {
            FlowType ft = prev.getFlowType();
            if (ft.isTerminal() || (ft.isJump() && ft.isUnConditional())) return true;
        }
        return false;
    }

    @Override
    public void run() throws Exception {
        mem = currentProgram.getMemory();
        listing = currentProgram.getListing();
        text = mem.getBlock(".text");
        int made = 0;
        TreeSet<Address> rejected = new TreeSet<>();
        for (int pass = 0; pass < 6; pass++) {
            int before = made;
            rejected.clear();
            for (MemoryBlock blk : mem.getBlocks()) {
                if (blk.isExecute() || !blk.isInitialized()) continue;
                Address a = blk.getStart();
                Address end = blk.getEnd().subtract(3);
                while (a.compareTo(end) <= 0) {
                    long v = mem.getInt(a) & 0xffffffffL;
                    Address t = toAddr(v);
                    Address here = a;
                    boolean aligned = (here.getOffset() & 3) == 0;
                    a = a.add(1);
                    if (!text.contains(t) || getFunctionContaining(t) != null) continue;
                    // pointers stored at odd addresses (packed structures in .data) are only
                    // believed when the target sits right after int3 padding on a 16-byte boundary
                    if (!aligned && !((t.getOffset() & 15) == 0 && b(t, 1) == 0xCC)) continue;
                    Data dd = listing.getDefinedDataContaining(here);
                    if (dd != null && dd.getDataType() instanceof AbstractStringDataType) continue;   // inside text
                    if (listing.getDefinedDataContaining(t) != null) continue;
                    Instruction at = listing.getInstructionAt(t);
                    if (at == null && listing.getInstructionContaining(t) != null) { rejected.add(t); continue; }   // mid-instruction
                    if (!plausibleStart(t)) { rejected.add(t); continue; }
                    if (at == null) new DisassembleCommand(t, null, true).applyTo(currentProgram, monitor);
                    if (listing.getInstructionAt(t) != null && new CreateFunctionCmd(t).applyTo(currentProgram, monitor)) made++;
                    else rejected.add(t);
                }
            }
            println("pass " + pass + ": +" + (made - before) + " rejected=" + rejected.size());
            if (made == before) break;
        }
        if (getScriptArgs().length > 0) {
            try (PrintWriter w = new PrintWriter(new FileWriter(getScriptArgs()[0]))) {
                for (Address t : rejected) w.println(t);
            }
        }
        // the two missed switch tables in FGUY.exe (4 entries each, bounds checked by CMP EAX,3 / JA)
        long[][] sw = { {0x5bde31L, 0x5bde9cL}, {0x5bdeeaL, 0x5bdf08L} };
        if (!currentProgram.getName().equalsIgnoreCase("FGUY.exe")) sw = new long[0][];
        ReferenceManager rm = currentProgram.getReferenceManager();
        for (long[] s : sw) {
            for (int i = 0; i < 4; i++) {
                Address tgt = toAddr(mem.getInt(toAddr(s[1] + 4 * i)) & 0xffffffffL);
                rm.addMemoryReference(toAddr(s[0]), tgt, RefType.COMPUTED_JUMP, SourceType.USER_DEFINED, 0);
            }
        }
        println("recovered functions=" + made + " rejected candidates=" + rejected.size());
    }
}
