// Repairs places where real code could not be disassembled because a junk instruction sits
// in the way. The junk came from RecoverFuncs treating data values that merely look like
// code addresses (wide-character text such as 0x00560065, round numbers such as 0x00570000)
// as function pointers. For every "Bad Instruction ... conflicting instruction at X" bookmark:
// if the function containing X has no call or jump reference to its entry (only data), remove
// that function, clear its code, and disassemble the real flow again. Then the functions that
// flow into the repaired code are re-created so their bodies include it.
// args: "list" = only report.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import java.util.*;
import java.util.regex.*;

public class FixConflicts extends GhidraScript {
    boolean flowReferenced(Function f) {
        for (Reference r : getReferencesTo(f.getEntryPoint()))
            if (r.getReferenceType().isFlow()) return true;
        return false;
    }

    @Override
    public void run() throws Exception {
        boolean listOnly = getScriptArgs().length > 0 && getScriptArgs()[0].equals("list");
        Listing listing = currentProgram.getListing();
        BookmarkManager bm = currentProgram.getBookmarkManager();
        Pattern pat = Pattern.compile("conflicting instruction at ([0-9a-fA-F]+)");
        int total = 0, fixed = 0, kept = 0;
        for (int pass = 0; pass < 5; pass++) {
            List<Bookmark> marks = new ArrayList<>();
            Iterator<Bookmark> it = bm.getBookmarksIterator(BookmarkType.ERROR);
            while (it.hasNext()) { Bookmark b = it.next(); if (b.getComment() != null && b.getComment().contains("conflicting instruction")) marks.add(b); }
            if (pass == 0) total = marks.size();
            int did = 0;
            for (Bookmark b : marks) {
                Matcher m = pat.matcher(b.getComment());
                if (!m.find()) continue;
                Address bad = b.getAddress();
                Address x = toAddr(Long.parseLong(m.group(1), 16));
                Function junk = getFunctionContaining(x);
                Instruction before = listing.getInstructionBefore(bad);
                Function real = before == null ? null : getFunctionContaining(before.getAddress());
                if (listOnly) {
                    println(bad + " blocked by " + x + " in " + (junk == null ? "no function" : junk.getEntryPoint() + (flowReferenced(junk) ? " (called)" : " (data-only)"))
                            + "; code before belongs to " + (real == null ? null : real.getEntryPoint()));
                    continue;
                }
                if (junk != null && flowReferenced(junk)) { kept++; continue; }
                if (junk != null && real != null && junk.equals(real)) { kept++; continue; }
                AddressSetView clear;
                if (junk != null) { clear = new AddressSet(junk.getBody()); removeFunction(junk); }
                else {
                    // junk instructions outside any function: clear the run starting at x
                    AddressSet s = new AddressSet();
                    Instruction i = listing.getInstructionContaining(x);
                    for (int n = 0; i != null && n < 64 && getFunctionContaining(i.getAddress()) == null; n++) {
                        s.add(i.getMinAddress(), i.getMaxAddress());
                        Instruction nx = listing.getInstructionAt(i.getMaxAddress().add(1));
                        i = nx;
                    }
                    clear = s;
                }
                if (clear.isEmpty()) { kept++; continue; }
                listing.clearCodeUnits(clear.getMinAddress(), clear.getMaxAddress(), false);
                bm.removeBookmark(b);
                new DisassembleCommand(bad, null, true).applyTo(currentProgram, monitor);
                if (listing.getInstructionAt(bad) == null) { kept++; continue; }
                if (real != null) {
                    Address re = real.getEntryPoint();
                    removeFunction(real);
                    new CreateFunctionCmd(re).applyTo(currentProgram, monitor);
                }
                did++; fixed++;
            }
            if (listOnly) break;
            println("pass " + pass + ": bookmarks=" + marks.size() + " repaired=" + did);
            if (did == 0) break;
        }
        println("conflict bookmarks=" + total + " repaired=" + fixed + " left=" + kept);
    }
}
