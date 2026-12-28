// Writes every function Ghidra found in FGUY.exe as TSV:
// entry  name  body-ranges(start-end;...)  thunk  callingConvention  stackPurge
// and a second file with every indirect jump/call and its resolved targets (switch tables).
// Run: analyzeHeadless E:\fgm\ghidra FGUY -process FGUY.exe -noanalysis
//        -scriptPath <this folder> -postScript ExportFuncs.java <outdir>
import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.address.*;
import ghidra.program.model.symbol.*;
import java.io.*;

public class ExportFuncs extends GhidraScript {
    @Override
    public void run() throws Exception {
        String out = getScriptArgs().length > 0 ? getScriptArgs()[0] : "E:\\fgm";
        Listing listing = currentProgram.getListing();
        int nf = 0, ni = 0, nu = 0;
        try (PrintWriter w = new PrintWriter(new FileWriter(out + "\\funcs.tsv"))) {
            w.println("entry\tname\tbody\tthunk\tconv\tpurge");
            for (Function f : listing.getFunctions(true)) {
                StringBuilder b = new StringBuilder();
                for (AddressRange r : f.getBody()) {
                    if (b.length() > 0) b.append(';');
                    b.append(r.getMinAddress()).append('-').append(r.getMaxAddress());
                }
                w.println(f.getEntryPoint() + "\t" + f.getName() + "\t" + b + "\t" + f.isThunk()
                        + "\t" + f.getCallingConventionName() + "\t" + f.getStackPurgeSize());
                nf++;
            }
        }
        try (PrintWriter w = new PrintWriter(new FileWriter(out + "\\indirect.tsv"))) {
            w.println("addr\tfunc\tkind\ttargets");
            for (Instruction ins : listing.getInstructions(true)) {
                FlowType ft = ins.getFlowType();
                if (!(ft.isComputed())) continue;
                Function f = getFunctionContaining(ins.getAddress());
                StringBuilder t = new StringBuilder();
                for (Reference r : ins.getReferencesFrom()) {
                    if (r.getReferenceType().isFlow()) {
                        if (t.length() > 0) t.append(';');
                        t.append(r.getToAddress());
                    }
                }
                String kind = ft.isJump() ? "jmp" : (ft.isCall() ? "call" : ft.toString());
                if (ft.isJump() && t.length() == 0) nu++;
                w.println(ins.getAddress() + "\t" + (f == null ? "-" : f.getEntryPoint().toString())
                        + "\t" + kind + "\t" + t);
                ni++;
            }
        }
        println("functions=" + nf + " indirect=" + ni + " unresolved_jumps=" + nu);
    }
}
