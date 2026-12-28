// Tries to disassemble at the given addresses and prints the instructions that result
// (or why not), to diagnose code Ghidra's analysis skipped.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;

public class Disasm extends GhidraScript {
    @Override
    public void run() throws Exception {
        Listing l = currentProgram.getListing();
        for (String s : getScriptArgs()) {
            Address a = toAddr(Long.parseLong(s, 16));
            DisassembleCommand cmd = new DisassembleCommand(a, null, true);
            boolean ok = cmd.applyTo(currentProgram, monitor);
            println(s + " disassemble=" + ok + " msg=" + cmd.getStatusMsg() + " set=" + cmd.getDisassembledAddressSet());
            Address p = a;
            for (int i = 0; i < 12; i++) {
                CodeUnit cu = l.getCodeUnitAt(p);
                if (cu == null) { println("   " + p + " (nothing)"); break; }
                println("   " + p + " " + cu + (cu instanceof Instruction ? "" : "   <- not an instruction"));
                p = cu.getMaxAddress().add(1);
            }
            for (ghidra.program.model.listing.Bookmark b : currentProgram.getBookmarkManager().getBookmarks(a))
                println("   bookmark: " + b.getTypeString() + " " + b.getCategory() + " " + b.getComment());
        }
    }
}
