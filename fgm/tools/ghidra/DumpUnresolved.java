// Lists every computed jump with no flow targets: address, containing function (or '-'),
// the instruction text, the 3 instructions before it, and the memory block it lives in.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.io.*;

public class DumpUnresolved extends GhidraScript {
    @Override
    public void run() throws Exception {
        String out = getScriptArgs().length > 0 ? getScriptArgs()[0] : "E:\\fgm";
        Listing listing = currentProgram.getListing();
        try (PrintWriter w = new PrintWriter(new FileWriter(out + "\\unresolved.tsv"))) {
            w.println("addr\tfunc\tblock\tins\tprev");
            for (Instruction ins : listing.getInstructions(true)) {
                FlowType ft = ins.getFlowType();
                if (!ft.isComputed() || !ft.isJump()) continue;
                boolean has = false;
                for (Reference r : ins.getReferencesFrom())
                    if (r.getReferenceType().isFlow()) has = true;
                if (has) continue;
                Function f = getFunctionContaining(ins.getAddress());
                StringBuilder p = new StringBuilder();
                Instruction q = ins.getPrevious();
                for (int i = 0; i < 3 && q != null; i++, q = q.getPrevious())
                    p.insert(0, q.getAddress() + ": " + q + " | ");
                w.println(ins.getAddress() + "\t" + (f == null ? "-" : f.getEntryPoint().toString())
                        + "\t" + currentProgram.getMemory().getBlock(ins.getAddress()).getName()
                        + "\t" + ins + "\t" + p);
            }
        }
    }
}
