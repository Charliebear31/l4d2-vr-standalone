// Adds function entries Ghidra and RecoverFuncs did not find:
//  1. every MSVC virtual-call thunk in .text: "mov eax,[ecx]; jmp [eax+N]" (8B 01 FF 60 nn /
//     8B 01 FF A0 nnnnnnnn / 8B 01 FF 20) that starts on a 16-byte boundary after int3 padding
//     and is not inside a function. These are only reached through pointers the game stores
//     in packed data (e.g. 0x46c7a0, called from 0x454366).
//  2. every address listed in the file given as the first argument (one hex address per line,
//     '#' comments): entries found at run time ("call to X: not a translated function").
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.io.*;
import java.util.*;

public class AddEntries extends GhidraScript {
    int made = 0, failed = 0;
    // padding between functions: int3 (MSVC, the exe) or nop (the FMOD DLLs)
    static boolean pad(int x) { return x == 0xCC || x == 0x90; }

    // relocated dwords inside executable blocks: operands, and runs of them = jump tables that
    // MSVC puts after a function (L4D2 d3d9 0x20126ab4: a table after a no-return call, preceded
    // by a nop, was made into a function, and its junk "jumps" broke the next function). A
    // function never starts on a relocated dword.
    Set<Long> codeRelocs = null;
    boolean inTable(Address t) {
        if (codeRelocs == null) {
            codeRelocs = new HashSet<>();
            Iterator<ghidra.program.model.reloc.Relocation> it = currentProgram.getRelocationTable().getRelocations();
            while (it.hasNext()) {
                ghidra.program.model.reloc.Relocation rl = it.next();
                if (rl.getType() != 3) continue;   // HIGHLOW only: type 0 is block padding at page starts
                Address a = rl.getAddress();
                MemoryBlock blk = currentProgram.getMemory().getBlock(a);
                if (blk != null && blk.isExecute()) codeRelocs.add(a.getOffset());
            }
            println("relocated dwords in code=" + codeRelocs.size());
        }
        long v = t.getOffset();
        for (long k = v - 3; k <= v; k++) if (codeRelocs.contains(k)) return true;   // starts on/inside one
        return false;
    }

    boolean hasReloc(Instruction ins) {
        inTable(ins.getAddress());   // fills codeRelocs
        long a = ins.getAddress().getOffset();
        for (long k = a; k < a + ins.getLength(); k++) if (codeRelocs.contains(k)) return true;
        return false;
    }

    void add(Address t, String why) throws Exception {
        if (getFunctionAt(t) != null) return;
        if (inTable(t)) { println("  " + t + " (" + why + ") is a relocated dword (jump table), skipped"); failed++; return; }
        Listing l = currentProgram.getListing();
        if (l.getInstructionAt(t) == null) {
            if (l.getInstructionContaining(t) != null || l.getDefinedDataContaining(t) != null) {
                // something else claims these bytes; clear it (only when it is not a function body)
                if (getFunctionContaining(t) != null) { println("  " + t + " (" + why + ") is inside function " + getFunctionContaining(t).getEntryPoint()); failed++; return; }
                CodeUnit cu = l.getCodeUnitContaining(t);
                l.clearCodeUnits(cu.getMinAddress(), cu.getMaxAddress().add(16), false);
            }
            new DisassembleCommand(t, null, true).applyTo(currentProgram, monitor);
        }
        if (l.getInstructionAt(t) != null && new CreateFunctionCmd(t).applyTo(currentProgram, monitor) && getFunctionAt(t) != null) made++;
        else { println("  could not create " + t + " (" + why + ")"); failed++; }
    }

    @Override
    public void run() throws Exception {
        Memory mem = currentProgram.getMemory();
        MemoryBlock text = mem.getBlock(".text");
        byte[] b = new byte[(int) text.getSize()];
        text.getBytes(text.getStart(), b);
        long base = text.getStart().getOffset();
        int thunks = 0;
        for (int i = 16; i + 5 < b.length; i += 16) {
            if ((b[i - 1] & 0xff) != 0xCC) continue;
            if ((b[i] & 0xff) != 0x8B || (b[i + 1] & 0xff) != 0x01 || (b[i + 2] & 0xff) != 0xFF) continue;
            int m = b[i + 3] & 0xff;
            if (m != 0x60 && m != 0xA0 && m != 0x20) continue;
            Address t = toAddr(base + i);
            if (getFunctionContaining(t) != null) continue;
            thunks++;
            add(t, "vcall thunk");
        }
        // 3. data pointers (vtable slots) into the MIDDLE of a function, at a spot that starts on a
        //    16-byte boundary after int3 padding: a real function Ghidra merged into the one before
        //    it (e.g. 0x742490, a destructor the function at 0x742480 jumps to). Split it out.
        int split = 0;
        Listing listing = currentProgram.getListing();
        // a rebased DLL keeps its data unrelocated: pointers still use the PE header's ImageBase
        Address ib = currentProgram.getImageBase();
        long origBase = ib.getOffset();
        try { origBase = mem.getInt(ib.add(mem.getInt(ib.add(0x3c)) + 0x34)) & 0xffffffffL; } catch (Exception e) { }
        long delta = ib.getOffset() - origBase;
        println("image base " + ib + ", data pointers use " + Long.toHexString(origBase));
        for (MemoryBlock blk : mem.getBlocks()) {
            if (blk.isExecute() || !blk.isInitialized()) continue;
            for (Address a = blk.getStart(); a.compareTo(blk.getEnd().subtract(3)) <= 0; a = a.add(4)) {
                long v = ((mem.getInt(a) & 0xffffffffL) + delta) & 0xffffffffL;
                if (v <= base || v >= base + b.length || (v & 15) != 0) continue;   // v == base: no byte before it
                Address t = toAddr(v);
                Function f = getFunctionContaining(t);
                if (!pad(b[(int) (v - base) - 1] & 0xff)) continue;
                if (f == null) {                     // code nobody reached (e.g. fmod_event 0x10022810)
                    int before = made;
                    add(t, "data pointer at " + a);
                    if (made > before) split++;
                    continue;
                }
                if (f.getEntryPoint().equals(t)) continue;
                if (listing.getInstructionAt(t) == null || inTable(t)) continue;
                Address fe = f.getEntryPoint();
                removeFunction(f);
                if (new CreateFunctionCmd(t).applyTo(currentProgram, monitor)) split++;
                new CreateFunctionCmd(fe).applyTo(currentProgram, monitor);
            }
        }
        println("functions split out of others or made from data pointers=" + split);

        // 4. constants inside instructions that point at code (callbacks registered with
        //    "push offset f" / "mov [x], offset f", e.g. 0x646e30, 0x98cb70): a function start
        //    when it sits after int3 padding or a ret, on a 4-byte boundary, and is not a function.
        int imm = 0;
        for (Instruction ins : listing.getInstructions(true)) {
            for (int op = 0; op < ins.getNumOperands(); op++) {
                for (Object o : ins.getOpObjects(op)) {
                  long v0;
                  if (o instanceof ghidra.program.model.scalar.Scalar) v0 = ((ghidra.program.model.scalar.Scalar) o).getUnsignedValue();
                  else if (o instanceof Address) v0 = ((Address) o).getOffset();
                  else continue;
                  // a rebased DLL keeps its code bytes unrelocated too: "mov eax, offset cont" in a
                  // catch funclet (d3d9 0x2002f504 -> 0x1002f514) is the PE-base value
                  for (long v : new long[] { v0, (v0 + delta) & 0xffffffffL }) {
                    if (v != v0 && !hasReloc(ins)) continue;   // only operands the loader relocates are addresses
                    if (v <= base || v >= base + b.length || (v & 3) != 0) continue;
                    Address t = toAddr(v);
                    if (getFunctionAt(t) != null) continue;
                    int prev = b[(int) (v - base) - 1] & 0xff;
                    if (!pad(prev) && prev != 0xC3) continue;
                    if (ins.getFlowType().isCall() || ins.getFlowType().isJump()) continue;   // handled by FixCallTargets
                    Function f = getFunctionContaining(t);
                    if (f != null) {
                        if (listing.getInstructionAt(t) == null || inTable(t)) continue;
                        Address fe = f.getEntryPoint();
                        removeFunction(f);
                        if (new CreateFunctionCmd(t).applyTo(currentProgram, monitor)) imm++;
                        new CreateFunctionCmd(fe).applyTo(currentProgram, monitor);
                    } else {
                        int before = made;
                        add(t, "immediate in " + ins.getAddress());
                        if (made > before) imm++;
                    }
                  }
                }
            }
        }
        println("functions from instruction operands=" + imm);
        int listed = 0;
        if (getScriptArgs().length > 0 && new File(getScriptArgs()[0]).exists()) {
            try (BufferedReader r = new BufferedReader(new FileReader(getScriptArgs()[0]))) {
                for (String line; (line = r.readLine()) != null; ) {
                    line = line.split("#")[0].trim();
                    if (line.isEmpty()) continue;
                    listed++;
                    add(toAddr(Long.parseLong(line, 16)), "listed");
                }
            }
        }
        println("vcall thunks outside functions=" + thunks + " listed=" + listed + " made=" + made + " failed=" + failed);
    }
}
