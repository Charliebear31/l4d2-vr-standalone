// Makes every direct CALL target in .text a function entry of its own.
// Ghidra had folded some small functions into the body of an exception-cleanup stub that
// tail-jumps to them (the stub was created first, so the jump target became part of its body).
// For such a target T inside function F: remove F, create a function at T, re-create F
// (its body now ends at the jump to T). Repeats until nothing changes.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.util.*;

public class FixCallTargets extends GhidraScript {
    @Override
    public void run() throws Exception {
        Listing listing = currentProgram.getListing();
        MemoryBlock text = currentProgram.getMemory().getBlock(".text");
        int total = 0;
        for (int pass = 0; pass < 6; pass++) {
            TreeSet<Address> want = new TreeSet<>();
            for (Instruction ins : listing.getInstructions(true)) {
                FlowType ft = ins.getFlowType();
                Function own = getFunctionContaining(ins.getAddress());
                // code outside every function that something refers to (function pointers
                // taken in code, e.g. "push offset f")
                if (own == null && currentProgram.getReferenceManager().hasReferencesTo(ins.getAddress()))
                    want.add(ins.getAddress());
                if (ft.isCall()) {
                    for (Address t : ins.getFlows())
                        if (text.contains(t) && getFunctionAt(t) == null) want.add(t);
                    // Ghidra decided the callee never returns and stopped: the code after the
                    // call becomes a continuation function (unless it is int3 padding)
                    Address nx = ins.getMaxAddress().add(1);
                    if (ins.getFallThrough() == null && text.contains(nx) && getFunctionAt(nx) == null
                            && (getFunctionContaining(nx) == null || !getFunctionContaining(nx).equals(own))) {
                        int b0 = currentProgram.getMemory().getByte(nx) & 0xff;
                        if (b0 != 0xCC && b0 != 0x00) want.add(nx);
                    }
                } else if (ft.isJump() && !ft.isComputed()) {
                    // a jump that leaves its own function must land on a function entry
                    Function f = getFunctionContaining(ins.getAddress());
                    for (Address t : ins.getFlows()) {
                        if (!text.contains(t) || getFunctionAt(t) != null) continue;
                        Function g = getFunctionContaining(t);
                        if (f == null || g == null || !f.equals(g)) want.add(t);
                    }
                }
            }
            int made = 0, failed = 0;
            for (Address t : want) {
                if (getFunctionAt(t) != null) continue;
                if (listing.getInstructionAt(t) == null) {
                    if (listing.getInstructionContaining(t) != null) { failed++; continue; }   // mid-instruction: junk caller
                    new DisassembleCommand(t, null, true).applyTo(currentProgram, monitor);
                    if (listing.getInstructionAt(t) == null) { failed++; continue; }
                }
                Function f = getFunctionContaining(t);
                Address fe = null;
                if (f != null) { fe = f.getEntryPoint(); removeFunction(f); }
                boolean ok = new CreateFunctionCmd(t).applyTo(currentProgram, monitor);
                if (fe != null && getFunctionAt(fe) == null) new CreateFunctionCmd(fe).applyTo(currentProgram, monitor);
                if (ok && getFunctionAt(t) != null) made++; else failed++;
            }
            println("pass " + pass + ": wanted=" + want.size() + " made=" + made + " failed=" + failed);
            total += made;
            if (made == 0) break;
        }
        println("call targets made into functions=" + total);
    }
}
