// Probe: print the code units, functions and flow overrides around an address (read-only).
// args: <hex address> [count]
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;

public class Probe extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] a = getScriptArgs();
        int n = a.length > 1 ? Integer.parseInt(a[1]) : 12;
        for (String one : a[0].split("[,;+]")) { println("=== " + one); probe(toAddr(Long.parseLong(one, 16)), n); }
    }

    void probe(Address p, int n) throws Exception {
        Listing l = currentProgram.getListing();
        Address q = p.subtract(16);
        for (int i = 0; i < n + 8; i++) {
            CodeUnit cu = l.getCodeUnitAt(q);
            if (cu == null) cu = l.getCodeUnitContaining(q);
            if (cu == null) { println(q + " nothing"); q = q.add(1); continue; }
            Function f = getFunctionContaining(cu.getAddress());
            String extra = "";
            if (cu instanceof Instruction) {
                Instruction ins = (Instruction) cu;
                extra = " flow=" + ins.getFlowType() + " override=" + ins.getFlowOverride() + " fallthrough=" + ins.getFallThrough();
            }
            println(cu.getAddress() + " [" + cu.getLength() + "] " + cu + "   in " + (f == null ? "-" : f.getName() + " " + f.getBody().getMinAddress() + ".." + f.getBody().getMaxAddress()) + extra);
            q = cu.getAddress().add(cu.getLength());
        }
        for (ghidra.program.model.symbol.Reference r : getReferencesTo(p))
            println("ref to " + p + " from " + r.getFromAddress() + " type " + r.getReferenceType() + " source " + r.getSource());
        java.util.Iterator<ghidra.program.model.reloc.Relocation> it = currentProgram.getRelocationTable().getRelocations(new ghidra.program.model.address.AddressSet(p.subtract(64), p.add(64)));
        while (it.hasNext()) {
            ghidra.program.model.reloc.Relocation r = it.next();
            println("reloc " + r.getAddress() + " type " + r.getType() + " len " + r.getLength());
        }
    }
}
