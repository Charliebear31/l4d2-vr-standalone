// Moves the program to a new image base (applying its relocations), before analysis.
// The game's DLLs all prefer 0x10000000; each gets its own slot in the guest address space.
// arg: new base in hex
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;

public class Rebase extends GhidraScript {
    @Override
    public void run() throws Exception {
        long base = Long.parseLong(getScriptArgs()[0].replace("0x", ""), 16);
        Address old = currentProgram.getImageBase();
        currentProgram.setImageBase(toAddr(base), true);
        println("rebased " + currentProgram.getName() + " from " + old + " to " + currentProgram.getImageBase());
    }
}
