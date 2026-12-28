// Prints what Ghidra has at the given addresses: instruction/data, containing function,
// references to it, and what happens when a function is created there.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;

public class Probe extends GhidraScript {
    @Override
    public void run() throws Exception {
        Listing l = currentProgram.getListing();
        for (String s : getScriptArgs()) {
            Address a = toAddr(Long.parseLong(s, 16));
            Instruction i = l.getInstructionAt(a);
            Instruction ic = l.getInstructionContaining(a);
            Data d = l.getDataContaining(a);
            Function f = getFunctionContaining(a);
            StringBuilder r = new StringBuilder();
            for (Reference ref : getReferencesTo(a)) r.append(ref.getFromAddress()).append(':').append(ref.getReferenceType()).append(' ');
            println(s + " ins=" + i + " containingIns=" + (ic == null ? null : ic.getAddress() + " " + ic)
                    + " data=" + (d == null ? null : d.getAddress() + " " + d.getDataType().getName() + " defined=" + d.isDefined())
                    + " func=" + (f == null ? null : f.getEntryPoint()) + " refs=[" + r + "]");
            if (i != null && getFunctionAt(a) == null) {
                CreateFunctionCmd cmd = new CreateFunctionCmd(a);
                boolean ok = cmd.applyTo(currentProgram, monitor);
                println("   create: " + ok + " " + cmd.getStatusMsg() + " -> " + getFunctionAt(a));
            }
        }
    }
}
