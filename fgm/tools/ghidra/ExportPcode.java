// Exports raw p-code for every function in FGUY.exe, the input of the x86 -> C translator.
// Files in <outdir>:
//   regs.tsv    register name, offset, size (register space)
//   userops.tsv CALLOTHER index -> name
//   pcode.txt   per function:
//     F <entry hex> <name>
//     I <addr hex> <len> <disasm>
//     <opcode> <out|_> <in> <in> ...     varnode = space:offset:size  (spaces: r u c m s)
// Instructions are listed per function in address order; an instruction shared by two
// functions is listed under both.
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.*;
import ghidra.program.model.lang.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.pcode.*;
import java.io.*;

public class ExportPcode extends GhidraScript {
    static String vn(Varnode v) {
        if (v == null) return "_";
        AddressSpace s = v.getAddress().getAddressSpace();
        char c;
        if (v.isConstant()) c = 'c';
        else if (v.isRegister()) c = 'r';
        else if (v.isUnique()) c = 'u';
        else if (s.getName().equals("ram")) c = 'm';
        else c = 's';
        return c + ":" + Long.toHexString(v.getOffset()) + ":" + v.getSize();
    }

    @Override
    public void run() throws Exception {
        String out = getScriptArgs().length > 0 ? getScriptArgs()[0] : "E:\\fgm\\pcode";
        new File(out).mkdirs();
        Language lang = currentProgram.getLanguage();
        try (PrintWriter w = new PrintWriter(new FileWriter(out + "\\regs.tsv"))) {
            for (Register r : lang.getRegisters())
                if (r.getAddress().isRegisterAddress())
                    w.println(r.getName() + "\t" + Long.toHexString(r.getOffset()) + "\t" + r.getMinimumByteSize());
        }
        try (PrintWriter w = new PrintWriter(new FileWriter(out + "\\userops.tsv"))) {
            for (int i = 0; i < lang.getNumberOfUserDefinedOpNames(); i++)
                w.println(i + "\t" + lang.getUserDefinedOpName(i));
        }
        Listing listing = currentProgram.getListing();
        long nf = 0, ni = 0, np = 0;
        try (PrintWriter w = new PrintWriter(new BufferedWriter(new FileWriter(out + "\\pcode.txt"), 1 << 20))) {
            for (Function f : listing.getFunctions(true)) {
                if (monitor.isCancelled()) break;
                w.println("F " + f.getEntryPoint() + " " + f.getName());
                nf++;
                for (Instruction ins : listing.getInstructions(f.getBody(), true)) {
                    w.println("I " + ins.getAddress() + " " + ins.getLength() + " " + ins);
                    ni++;
                    for (PcodeOp op : ins.getPcode()) {
                        StringBuilder b = new StringBuilder(op.getMnemonic()).append(' ').append(vn(op.getOutput()));
                        for (Varnode in : op.getInputs()) b.append(' ').append(vn(in));
                        w.println(b);
                        np++;
                    }
                }
            }
        }
        println("functions=" + nf + " instructions=" + ni + " pcode_ops=" + np);
    }
}
