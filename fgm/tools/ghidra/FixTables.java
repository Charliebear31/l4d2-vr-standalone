// Repairs switch tables Ghidra decoded as code. MSVC puts a function's jump table after its last
// instruction; after a no-return call (L4D2 d3d9 0x20126aad: call __fastfail, nop, table at
// 0x20126ab4) Ghidra falls through into the table. Its junk branches then land inside the next
// real function and disassemble from the middle of its instructions (0x20126b45 inside
// 0x20126b44), which splits that function into pieces that are wrong code.
// For every run of 3+ relocated dwords in an executable block that has instructions on it:
//  1. note where its junk instructions branch to, remove functions starting in the run, clear it
//     and make it dwords;
//  2. for each junk target: clear the stretch from the real function before it (the function
//     entry after int3 padding) to the next such entry, disassemble that function again and make
//     it a function; functions in the stretch that code outside it calls are made again too.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.data.DWordDataType;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import ghidra.program.model.symbol.*;
import java.util.*;

public class FixTables extends GhidraScript {
    Memory mem;

    List<Function> funcs(Address a, Address b) {
        List<Function> r = new ArrayList<>();
        for (Function x : currentProgram.getFunctionManager().getFunctions(new AddressSet(a, b), true)) r.add(x);
        return r;
    }

    // A table Ghidra decoded as code never had its switch recovered, so its case blocks were never
    // disassembled (d3d9 0x20038d1d "jmp [eax*4+table]": case 0x20038d39 was missing). For a table
    // that is data now: find the jump that indexes it (an operand equal to the table's address as
    // the unrelocated code spells it), disassemble every entry and add it as a computed-jump
    // reference of that jump, then grow the function's body over the new cases.
    int resolved = 0, cases = 0;
    long delta = Long.MIN_VALUE;

    void resolve(Address s, Address e) throws Exception {
        Listing l = currentProgram.getListing();
        if (l.getInstructionContaining(s) != null) return;
        if (delta == Long.MIN_VALUE) {
            Address ib = currentProgram.getImageBase();
            long orig = ib.getOffset();
            try { orig = mem.getInt(ib.add(mem.getInt(ib.add(0x3c)) + 0x34)) & 0xffffffffL; } catch (Exception x) { }
            delta = ib.getOffset() - orig;
        }
        // MSVC puts the table after the function's end, which can be far from the jump
        // (materialsystem 0x22741837 indexes 0x227422c0, 0xa89 bytes on). Several tables can sit
        // back to back in one run of relocated dwords (materialsystem 0x22742314 and 0x2274232c):
        // every computed jump whose operand points into the run owns the part of the run from
        // that address to the next table's start.
        Address from = s.subtract(Math.min(0x8000, s.getOffset() - mem.getBlock(s).getStart().getOffset()));
        TreeMap<Long, Instruction> starts = new TreeMap<>();
        for (Instruction ins : l.getInstructions(new AddressSet(from, s.subtract(1)), true)) {
            if (!ins.getFlowType().isJump() || !ins.getFlowType().isComputed()) continue;
            for (int op = 0; op < ins.getNumOperands(); op++)
                for (Object o : ins.getOpObjects(op)) {
                    long v = o instanceof ghidra.program.model.scalar.Scalar ? ((ghidra.program.model.scalar.Scalar) o).getUnsignedValue()
                           : o instanceof Address ? ((Address) o).getOffset() : -1;
                    if (v < 0) continue;
                    for (long cand : new long[] { v, (v + delta) & 0xffffffffL })
                        if (cand >= s.getOffset() && cand < e.getOffset() && (cand - s.getOffset()) % 4 == 0) starts.put(cand, ins);
                }
        }
        for (Map.Entry<Long, Instruction> en : starts.entrySet()) {
            Long next = starts.higherKey(en.getKey());
            resolveOne(en.getValue(), toAddr(en.getKey()), next != null ? toAddr(next) : e);
        }
    }

    void resolveOne(Instruction jmp, Address s, Address e) throws Exception {
        Listing l = currentProgram.getListing();
        Set<Address> have = new HashSet<>(Arrays.asList(jmp.getFlows()));
        int added = 0;
        for (Address a = s; a.compareTo(e) < 0; a = a.add(4)) {
            Address t = toAddr(((mem.getInt(a) & 0xffffffffL) + delta) & 0xffffffffL);
            MemoryBlock tb = mem.getBlock(t);
            if (tb == null || !tb.isExecute() || have.contains(t)) continue;
            if (l.getInstructionAt(t) == null) new DisassembleCommand(t, null, true).applyTo(currentProgram, monitor);
            jmp.addOperandReference(0, t, ghidra.program.model.symbol.RefType.COMPUTED_JUMP, SourceType.ANALYSIS);
            have.add(t);
            added++;
        }
        if (added == 0) return;
        resolved++; cases += added;
        Function f = getFunctionContaining(jmp.getAddress());
        if (f != null) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
        println("  switch at " + jmp.getAddress() + " (table " + s + "): " + added + " cases added");
    }

    int byteAt(Address a) { try { return mem.getByte(a) & 0xff; } catch (Exception e) { return -1; } }

    // after this instruction, does execution continue at its fall-through? For a CALL only when
    // the callee is a known function with a RET that is not a CRT no-return one (client
    // 0x25b0e9de CALL 0x2598bed0 returns; __CxxThrowException has a RET but never returns)
    boolean continuesAfter(Instruction ins) {
        if (!ins.getFlowType().isCall()) return true;
        Address[] fl = ins.getFlows();
        if (fl.length != 1) return false;
        return continuesAfterCall(currentProgram.getFunctionManager().getFunctionAt(fl[0]));
    }
    boolean noretName(Function f) {
        String nm = f.getName().toLowerCase();
        for (String k : new String[] { "throw", "exit", "abort", "noreturn", "gsfailure", "terminate",
                                       "fastfail", "watson", "raise_securityfailure", "longjmp", "unexpected" })
            if (nm.contains(k)) return true;
        return false;
    }
    boolean continuesAfterCall(Function f) {
        if (f == null || noretName(f)) return false;
        boolean ret = false;
        for (Instruction x : currentProgram.getListing().getInstructions(f.getBody(), true))
            if (x.getFlowType().isTerminal() && x.getMnemonicString().startsWith("RET")) { ret = true; break; }
        if (!ret) return false;
        if (!f.hasNoReturn()) return true;
        // Ghidra's no-return discovery also flags plain functions (client 0x258011f0, the
        // g_pMemAlloc->Free wrapper: PUSH EBP .. CALL EDX; POP EBP; RET, 2170 callers cut off).
        // Trust the flag only when the body calls something that really does not return.
        for (Instruction x : currentProgram.getListing().getInstructions(f.getBody(), true)) {
            if (!x.getFlowType().isCall()) continue;
            for (Address t : x.getFlows()) {
                Function g = currentProgram.getFunctionManager().getFunctionAt(t);
                if (g == null) continue;
                if (g.isThunk()) g = g.getThunkedFunction(true);
                if (g != null && g != f && (noretName(g) || (g.hasNoReturn() && g.isExternal()))) return false;
            }
        }
        return true;
    }

    // a function entry that follows int3 padding (where MSVC starts functions)
    boolean padded(Address a) { return byteAt(a.subtract(1)) == 0xCC; }

    @Override
    public void run() throws Exception {
        mem = currentProgram.getMemory();
        Listing l = currentProgram.getListing();
        List<Long> rel = new ArrayList<>();
        Iterator<ghidra.program.model.reloc.Relocation> it = currentProgram.getRelocationTable().getRelocations();
        // only IMAGE_REL_BASED_HIGHLOW (3): PE relocation blocks also hold type-0 padding entries,
        // which Ghidra records at the page's first address (shaderapidx9 0x22a2d000: a page start
        // next to a table made the "table" start 4 bytes early and real code became data)
        List<Address> pad0 = new ArrayList<>();
        while (it.hasNext()) {
            ghidra.program.model.reloc.Relocation rl = it.next();
            Address a = rl.getAddress();
            MemoryBlock blk = mem.getBlock(a);
            if (blk == null || !blk.isExecute()) continue;
            if (rl.getType() == 3) rel.add(a.getOffset()); else if (rl.getType() == 0) pad0.add(a);
        }
        Collections.sort(rel);
        // undo what the old version did at those page starts: data where code was
        Set<Long> relset = new HashSet<>(rel);
        int undone = 0;
        for (Address p : pad0) {
            // only a dword the old version made (undefined bytes are "data" to Ghidra too: d3d9
            // 0x205de000 is int3 padding, and clearing it took the next function's code)
            Data dt = l.getDataAt(p);
            if (dt == null || !dt.isDefined() || dt.getLength() != 4 || relset.contains(p.getOffset())) continue;
            if (l.getInstructionContaining(p.subtract(1)) == null) continue;
            int b0 = byteAt(p);
            if (b0 == 0xCC || b0 == 0x90) continue;
            Address q = p;
            while (true) {
                Data dq = l.getDataAt(q);
                if (dq == null || !dq.isDefined() || dq.getLength() != 4 || relset.contains(q.getOffset())) break;
                l.clearCodeUnits(q, q.add(3), false); q = q.add(4);
            }
            new DisassembleCommand(p, null, true).applyTo(currentProgram, monitor);
            Function f = getFunctionContaining(p.subtract(1));
            if (f != null) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
            undone++;
            println("  code at page start " + p + " was made data; disassembled again");
        }
        println("page starts repaired=" + undone);
        // any function whose entry lost its instruction (an earlier repair cleared it): disassemble
        // it again and recompute the body
        int reentered = 0;
        for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
            Address e = f.getEntryPoint();
            MemoryBlock eb = mem.getBlock(e);
            if (eb == null || !eb.isExecute() || l.getInstructionAt(e) != null) continue;
            Data de = l.getDataAt(e);
            if (de != null && de.isDefined()) l.clearCodeUnits(e, e.add(de.getLength() - 1), false);
            new DisassembleCommand(e, null, true).applyTo(currentProgram, monitor);
            CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
            reentered++;
            println("  function " + e + " had no instruction at its entry; disassembled again");
        }
        println("function entries disassembled again=" + reentered);
        // code that falls through into defined data (materialsystem 0x227417f6 MOV EDI,0xff fell
        // into a dword at 0x227417fc that hid CALL EDX): clear up to 32 bytes of non-relocated
        // data after the fall-through and disassemble again
        // calls that Ghidra's first analysis overrode to CALL_RETURN (call then end of function)
        // although the callee returns: the code after them was cut off into its own "function"
        // (client 0x25bd6c40 CALL 0x258011f0 = g_pMemAlloc->Free; the rest of FUN_25bd6ad0,
        // including a switch case, became FUN_25bd6c45)
        int unret = 0, unflagged = 0;
        {
            InstructionIterator ci = l.getInstructions(true);
            List<Instruction> fix = new ArrayList<>();
            while (ci.hasNext()) {
                Instruction ins = ci.next();
                if (ins.getFlowOverride() != FlowOverride.CALL_RETURN) continue;
                if (!ins.getFlowType().isCall()) continue;
                Address[] fl = ins.getFlows();
                if (fl.length != 1) continue;
                Function callee = currentProgram.getFunctionManager().getFunctionAt(fl[0]);
                if (callee == null) continue;
                // the override itself makes getFlowType a terminator: judge the callee directly
                if (!continuesAfterCall(callee)) continue;
                fix.add(ins);
            }
            for (Instruction ins : fix) {
                Function callee = currentProgram.getFunctionManager().getFunctionAt(ins.getFlows()[0]);
                if (callee != null && callee.hasNoReturn()) {
                    callee.setNoReturn(false);
                    if (unflagged++ < 40) println("  " + callee.getName() + " has a RET: no-return flag cleared");
                }
                ins.setFlowOverride(FlowOverride.NONE);
                Address ft = ins.getMaxAddress().add(1);
                Function after = currentProgram.getFunctionManager().getFunctionAt(ft);
                if (after != null) {
                    boolean called = false;
                    for (Reference in : currentProgram.getReferenceManager().getReferencesTo(ft))
                        if (in.getReferenceType().isCall() || in.getReferenceType().isData()) { called = true; break; }
                    if (!called) currentProgram.getFunctionManager().removeFunction(ft);
                }
                if (l.getInstructionAt(ft) == null) new DisassembleCommand(ft, null, true).applyTo(currentProgram, monitor);
                Function f = getFunctionContaining(ins.getMinAddress());
                if (f != null) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
                unret++;
                if (unret <= 40) println("  call at " + ins.getMinAddress() + " returns: CALL_RETURN override removed");
            }
        }
        println("calls wrongly overridden to CALL_RETURN=" + unret + " no-return flags cleared=" + unflagged);

        int fell = 0;
        Set<Address> tried = new HashSet<>();
        for (int pass = 0; pass < 6; pass++) {
            List<Address> todo = new ArrayList<>();
            InstructionIterator ii = l.getInstructions(true);
            while (ii.hasNext()) {
                Instruction ins = ii.next();
                Address ft = ins.getFallThrough();
                if (ft == null || l.getInstructionAt(ft) != null || tried.contains(ft)) continue;
                // after a CALL to a function that never returns the bytes can be a table; after
                // anything else they are code
                if (!continuesAfter(ins)) continue;
                MemoryBlock fb = mem.getBlock(ft);
                if (fb == null || !fb.isExecute()) continue;
                int b0 = byteAt(ft);
                if (b0 == 0xCC) continue;
                long o0 = ft.getOffset();
                if (relset.contains(o0) && relset.contains(o0 + 4) && relset.contains(o0 + 8)) continue;
                // into defined data, or into plain undecoded bytes an earlier repair cleared
                // (client 0x25af2549 after JNZ, engine 0x21a65780 CALL after POP EDI)
                todo.add(ft);
            }
            if (todo.isEmpty()) break;
            for (Address ft : todo) {
                tried.add(ft);
                // the instruction that belongs at ft; its own operand can be a relocated dword
                // right before a table (client 0x25838f0d JMP [ECX*4+disp32]: the disp32 at
                // 0x25838f10 is relocated, the table follows at 0x25838f14), so clear only it
                int len;
                try {
                    ghidra.app.util.PseudoInstruction pi = new ghidra.app.util.PseudoDisassembler(currentProgram).disassemble(ft);
                    if (pi == null) continue;
                    len = pi.getLength();
                } catch (Exception x) { continue; }
                boolean blocked = false;
                for (int k = 0; k < len; k++) {
                    Instruction other = l.getInstructionContaining(ft.add(k));
                    if (other != null) { blocked = true; break; }   // overlaps real code: leave it
                }
                if (blocked) continue;
                for (int k = 0; k < len; k++) {
                    Data dd = l.getDefinedDataContaining(ft.add(k));
                    if (dd != null) l.clearCodeUnits(dd.getAddress(), dd.getMaxAddress(), false);
                }
                new DisassembleCommand(ft, null, true).applyTo(currentProgram, monitor);
                if (l.getInstructionAt(ft) == null) continue;
                Function f = getFunctionContaining(ft.subtract(1));
                if (f != null) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
                fell++;
                if (fell <= 60) println("  fall-through into data/undecoded bytes at " + ft + "; disassembled again");
            }
        }
        println("fall-throughs into data repaired=" + fell);
        // code that falls through into undecoded bytes because a junk function starts a few bytes
        // on, inside the real instruction (client 0x25a691b0 MOV [..],EAX falls to 0x25a691b5;
        // FUN_25a691b7 "OR AL,0x7c..." starts in its operand). The junk function has no
        // references to its entry: remove it, clear its body, disassemble the fall-through.
        int junk = 0;
        {
            List<Address> todo = new ArrayList<>();
            InstructionIterator ii = l.getInstructions(true);
            while (ii.hasNext()) {
                Instruction ins = ii.next();
                Address ft = ins.getFallThrough();
                if (ft == null || l.getInstructionAt(ft) != null || l.getDefinedDataContaining(ft) != null) continue;
                if (!continuesAfter(ins)) continue;   // after a call only if the callee returns (client 0x25af2547 is a JNZ: allowed)
                int b0 = byteAt(ft);
                if (b0 == 0xCC || b0 == 0x90) continue;
                MemoryBlock fb = mem.getBlock(ft);
                if (fb == null || !fb.isExecute()) continue;
                todo.add(ft);
            }
            for (Address ft : todo) {
                Function jf = null;
                for (int k = 1; k < 16 && jf == null; k++) {
                    Function f = currentProgram.getFunctionManager().getFunctionAt(ft.add(k));
                    if (f != null) jf = f;
                    else if (l.getInstructionAt(ft.add(k)) != null && getFunctionContaining(ft.add(k)) != null
                             && !getFunctionContaining(ft.add(k)).getEntryPoint().equals(getFunctionContaining(ft.subtract(1)) == null ? null : getFunctionContaining(ft.subtract(1)).getEntryPoint())) {
                        jf = getFunctionContaining(ft.add(k));
                        if (jf.getEntryPoint().compareTo(ft) <= 0) jf = null;
                    }
                }
                if (jf == null) continue;
                // calls or jumps to it make it real; a DATA reference does not (client 0x25a691b7 is
                // "referenced" by a byte-table MOVZX)
                boolean called = false;
                for (Reference r : getReferencesTo(jf.getEntryPoint())) if (r.getReferenceType().isFlow()) called = true;
                if (called) continue;
                // the real instruction at the fall-through must cover the junk function's entry
                try {
                    ghidra.app.util.PseudoDisassembler pd = new ghidra.app.util.PseudoDisassembler(currentProgram);
                    ghidra.app.util.PseudoInstruction pi = pd.disassemble(ft);
                    if (pi == null || ft.add(pi.getLength()).compareTo(jf.getEntryPoint()) <= 0) continue;
                } catch (Exception x) { continue; }
                Address je = jf.getBody().getMaxAddress();
                removeFunction(jf);
                l.clearCodeUnits(ft, je, false);
                new DisassembleCommand(ft, null, true).applyTo(currentProgram, monitor);
                Function f = getFunctionContaining(ft.subtract(1));
                if (f != null) CreateFunctionCmd.fixupFunctionBody(currentProgram, f, monitor);
                junk++;
                if (junk <= 40) println("  junk function " + jf.getName() + " over the fall-through at " + ft + " removed");
            }
        }
        println("junk functions over fall-throughs removed=" + junk);
        int tables = 0, victims = 0;
        Set<Address> targets = new TreeSet<>();
        for (int i = 0; i < rel.size(); ) {
            int j = i;
            while (j + 1 < rel.size() && rel.get(j + 1) == rel.get(j) + 4) j++;
            // a leading dword that is the operand of an instruction starting before it is not
            // the table (client 0x25838f0d JMP [ECX*4+0x25838f14]: its disp32 at 0x25838f10)
            while (i <= j) {
                Instruction own = l.getInstructionContaining(toAddr(rel.get(i)));
                if (own == null || own.getMinAddress().getOffset() >= rel.get(i)) break;
                i++;
            }
            if (j - i >= 2) {
                Address s = toAddr(rel.get(i)), e = toAddr(rel.get(j) + 3);
                boolean code = false;
                for (Instruction ins : l.getInstructions(new AddressSet(s, e), true)) {
                    code = true;
                    for (Address t : ins.getFlows()) if (t.compareTo(s) < 0 || t.compareTo(e) > 0) targets.add(t);
                }
                Instruction first = l.getInstructionContaining(s);
                if (first != null) code = true;
                if (code) {
                    tables++;
                    println("table decoded as code at " + s + "-" + e);
                    Address cs = first != null ? first.getMinAddress() : s;
                    for (Function f : funcs(cs, e))
                        if (f.getEntryPoint().compareTo(s) >= 0) removeFunction(f);
                    Instruction last = l.getInstructionContaining(e);
                    Address ce = last != null ? last.getMaxAddress() : e;
                    l.clearCodeUnits(s, ce, false);
                    // the instruction before the table (the no-return call) keeps its bytes
                    for (Address a = s; a.compareTo(e) < 0; a = a.add(4)) {
                        try { createData(a, DWordDataType.dataType); } catch (Exception x) { }
                    }
                }
            }
            // any length: resolve only acts where a computed jump's operand points into the run
            // (d3d9 0x204a72cf JMP [EAX*4+0x204acaf4]: a 2-entry table, case 0x204a72d6 undecoded)
            if (j - i >= 2 || (j >= i && l.getInstructionContaining(toAddr(rel.get(i))) == null))
                resolve(toAddr(rel.get(i)), toAddr(rel.get(j) + 3));
            i = j + 1;
        }
        println("switch tables given their targets=" + resolved + " cases added=" + cases);
        // a switch case that lies in another function which nothing calls belongs to the switch's
        // function (client 0x25bd6b0b: case 0x25bd6c48 in FUN_25bd6c45, the code after a call
        // Ghidra took for no-return; pc2c had no label for it and the run stopped there)
        int absorbed = 0;
        {
            ReferenceManager rm = currentProgram.getReferenceManager();
            InstructionIterator ji = l.getInstructions(true);
            while (ji.hasNext()) {
                Instruction j = ji.next();
                if (j.getFlowType() != ghidra.program.model.symbol.RefType.COMPUTED_JUMP) continue;
                Function jf = getFunctionContaining(j.getMinAddress());
                if (jf == null) continue;
                boolean grew = false;
                for (Reference r : j.getReferencesFrom()) {
                    if (!r.getReferenceType().isJump()) continue;
                    Function cf = getFunctionContaining(r.getToAddress());
                    if (cf == null || cf.equals(jf)) continue;
                    boolean called = false;
                    for (Reference in : rm.getReferencesTo(cf.getEntryPoint()))
                        if (in.getReferenceType().isCall() || in.getReferenceType().isData()) { called = true; break; }
                    if (called) continue;
                    currentProgram.getFunctionManager().removeFunction(cf.getEntryPoint());
                    grew = true; absorbed++;
                    if (absorbed <= 40) println("  case " + r.getToAddress() + " of switch " + j.getMinAddress() + ": function " + cf.getName() + " folded into " + jf.getName());
                }
                if (grew) CreateFunctionCmd.fixupFunctionBody(currentProgram, jf, monitor);
            }
        }
        println("switch cases folded back into their function=" + absorbed);
        for (Address t : targets) {
            MemoryBlock tb = mem.getBlock(t);
            if (tb == null || !tb.isExecute()) continue;     // junk pointing outside the code
            Function f = getFunctionContaining(t);
            Address start = f != null ? f.getEntryPoint() : t;
            // walk back to the real function: an entry right after int3 padding
            Function g = f;
            while (g != null && !padded(g.getEntryPoint())) {
                Function prev = getFunctionBefore(g.getEntryPoint());
                if (prev == null || g.getEntryPoint().subtract(prev.getEntryPoint()) > 0x10000) break;
                g = prev;
            }
            if (g != null) start = g.getEntryPoint();
            Function n = getFunctionAfter(t);
            while (n != null && !padded(n.getEntryPoint())) n = getFunctionAfter(n.getEntryPoint());
            Address end = n != null ? n.getEntryPoint().subtract(1) : t.add(0x1000);
            if (end.subtract(start) > 0x20000) { println("  junk target " + t + ": stretch too long, left"); continue; }
            // functions in the stretch that outside code calls: make them again afterwards
            List<Address> keep = new ArrayList<>();
            for (Function x : funcs(start, end)) {
                Address xe = x.getEntryPoint();
                if (!xe.equals(start)) {
                    boolean outside = false;
                    for (Reference r : getReferencesTo(xe)) {
                        Address fa = r.getFromAddress();
                        if (fa.compareTo(start) < 0 || fa.compareTo(end) > 0) { outside = true; break; }
                    }
                    if (outside) keep.add(xe);
                }
                removeFunction(x);
            }
            l.clearCodeUnits(start, end, false);
            new DisassembleCommand(start, null, true).applyTo(currentProgram, monitor);
            new CreateFunctionCmd(start).applyTo(currentProgram, monitor);
            for (Address k : keep) {
                if (l.getInstructionAt(k) == null) new DisassembleCommand(k, null, true).applyTo(currentProgram, monitor);
                if (getFunctionAt(k) == null) new CreateFunctionCmd(k).applyTo(currentProgram, monitor);
            }
            victims++;
            println("  junk target " + t + ": function " + start + "-" + end + " disassembled again, " + keep.size() + " entries kept");
        }
        println("tables decoded as code=" + tables + " functions repaired=" + victims);
    }
}
