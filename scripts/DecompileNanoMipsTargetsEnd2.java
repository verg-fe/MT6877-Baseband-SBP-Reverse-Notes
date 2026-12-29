// Headless script for Ghidra 12.2 nanoMIPS:LE:32:default on MediaTek md1rom.bin
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileOptions;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.address.AddressSpace;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.listing.Listing;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.SourceType;
import ghidra.program.model.symbol.SymbolTable;

import java.io.BufferedReader;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

public class DecompileNanoMipsTargetsEnd2 extends GhidraScript {

    private Instruction disassembleRange(Listing listing, Address start, Address end) {
        Address addr = start;
        Instruction last = null;
        while (addr.compareTo(end) < 0) {
            Instruction insn = listing.getInstructionAt(addr);
            if (insn == null) { disassemble(addr); insn = listing.getInstructionAt(addr); }
            if (insn == null) break;
            last = insn;
            addr = addr.add(insn.getLength());
        }
        return last;
    }

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 3) {
            throw new IllegalArgumentException("Usage: <syms.tsv> <targets.txt> <out.txt>");
        }
        String symsPath = args[0];
        String targetsFile = args[1];
        String outPath = args[2];

        Memory mem = currentProgram.getMemory();
        AddressSpace defSpace = currentProgram.getAddressFactory().getDefaultAddressSpace();
        Listing listing = currentProgram.getListing();
        SymbolTable symtab = currentProgram.getSymbolTable();

        // Ensure block at 0x90000000 has R/X permissions (import at baseAddr 90000000)
        for (MemoryBlock blk : mem.getBlocks()) {
            blk.setRead(true);
            blk.setExecute(true);
        }

        Map<Long, String> symMap = new LinkedHashMap<>();
        Map<Long, Long> endMap = new LinkedHashMap<>();
        try (BufferedReader br = new BufferedReader(new InputStreamReader(new FileInputStream(symsPath), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                String[] parts = line.split("\t", 3);
                if (parts.length < 3) continue;
                try {
                    long va = Long.parseUnsignedLong(parts[0].replaceFirst("^0[xX]", ""), 16);
                    long ev = Long.parseUnsignedLong(parts[1].replaceFirst("^0[xX]", ""), 16);
                    if (va >= 0x90000000L && va < 0x92052cc0L) {
                        symMap.put(va, parts[2]);
                        endMap.put(va, ev);
                    }
                } catch (Exception ignored) {}
            }
        }
        println("Loaded " + symMap.size() + " high symbols into lookup map.");

        List<Long> targets = new ArrayList<>();
        Set<Long> seenTargets = new LinkedHashSet<>();
        try (BufferedReader tbr = new BufferedReader(new InputStreamReader(new FileInputStream(targetsFile), StandardCharsets.UTF_8))) {
            String tline;
            while ((tline = tbr.readLine()) != null) {
                tline = tline.split("#", 2)[0].trim();
                if (tline.isEmpty()) continue;
                long va = Long.parseUnsignedLong(tline.replaceFirst("^0[xX]", ""), 16);
                if (seenTargets.add(va)) targets.add(va);
            }
        }

        Set<Long> toPrepare = new LinkedHashSet<>(targets);
        for (long va : targets) {
            Address a = defSpace.getAddress(va);
            try {
                if (listing.getInstructionAt(a) == null) {
                    disassemble(a);
                }
                Function f = getFunctionAt(a);
                if (f == null) {
                    String fname = symMap.getOrDefault(va, String.format("sub_%08x", va));
                    Address endA = defSpace.getAddress(endMap.getOrDefault(va, va + 0x100) - 1);
                    disassembleRange(listing, a, endA);
                    Function containing = currentProgram.getFunctionManager().getFunctionContaining(a);
                    if (containing != null && !containing.getEntryPoint().equals(a)) {
                        currentProgram.getFunctionManager().removeFunction(containing.getEntryPoint());
                    }
                    for (java.util.Iterator<Function> oit = currentProgram.getFunctionManager().getFunctionsOverlapping(new ghidra.program.model.address.AddressSet(a, endA)); oit.hasNext(); ) {
                        Function of = oit.next();
                        if (!of.getEntryPoint().equals(a)) {
                            currentProgram.getFunctionManager().removeFunction(of.getEntryPoint());
                        }
                    }
                    f = currentProgram.getFunctionManager().createFunction(fname, null, a, new ghidra.program.model.address.AddressSet(a, endA), SourceType.USER_DEFINED);
                } else if (symMap.containsKey(va)) {
                    f.setName(symMap.get(va), SourceType.USER_DEFINED);
                }
                if (f != null) {
                    InstructionIterator it = listing.getInstructions(f.getBody(), true);
                    while (it.hasNext()) {
                        Instruction insn = it.next();
                        for (Reference r : insn.getReferencesFrom()) {
                            long dst = r.getToAddress().getOffset();
                            if (r.getReferenceType().isCall() && symMap.containsKey(dst)) {
                                toPrepare.add(dst);
                            }
                        }
                    }
                }
            } catch (Exception e) {
                println("Prep err @ " + Long.toHexString(va) + ": " + e.getMessage());
            }
        }

        for (long va : toPrepare) {
            Address a = defSpace.getAddress(va);
            try {
                if (listing.getInstructionAt(a) == null) {
                    disassemble(a);
                }
                Function f = getFunctionAt(a);
                String fname = symMap.getOrDefault(va, String.format("sub_%08x", va));
                if (f == null) {
                    Address endA = defSpace.getAddress(endMap.getOrDefault(va, va + 0x100) - 1);
                    disassembleRange(listing, a, endA);
                    currentProgram.getFunctionManager().createFunction(fname, null, a, new ghidra.program.model.address.AddressSet(a, endA), SourceType.USER_DEFINED);
                } else if (symMap.containsKey(va)) {
                    f.setName(fname, SourceType.USER_DEFINED);
                }
            } catch (Exception ignored) {}
        }

        int lblCnt = 0;
        for (Map.Entry<Long, String> ent : symMap.entrySet()) {
            long va = ent.getKey();
            Address a = defSpace.getAddress(va);
            if (symtab.getPrimarySymbol(a) == null) {
                try {
                    symtab.createLabel(a, ent.getValue(), SourceType.USER_DEFINED);
                    lblCnt++;
                } catch (Exception ignored) {}
            }
        }
        println("Created " + lblCnt + " primary labels.");

        DecompInterface ifc = new DecompInterface();
        ifc.setOptions(new DecompileOptions());
        if (!ifc.openProgram(currentProgram)) {
            throw new IllegalStateException("DecompInterface.openProgram failed");
        }

        try (Writer w = new OutputStreamWriter(new FileOutputStream(outPath), StandardCharsets.UTF_8)) {
            for (long va : targets) {
                Address a = defSpace.getAddress(va);
                Function f = getFunctionAt(a);
                String fname = (f != null) ? f.getName() : symMap.getOrDefault(va, String.format("sub_%08x", va));
                w.write("====================================================================\n");
                w.write(String.format("FUNC 0x%08x  %s\n", va, fname));
                w.write("====================================================================\n");
                if (f != null) {
                    DecompileResults res = ifc.decompileFunction(f, 30, monitor);
                    if (res != null && res.decompileCompleted() && res.getDecompiledFunction() != null) {
                        w.write("--- DECOMPILED C ---\n");
                        w.write(res.getDecompiledFunction().getC());
                        w.write("\n");
                    } else {
                        w.write("--- DECOMPILE FAILED: " + (res != null ? res.getErrorMessage() : "null") + "\n");
                    }
                    w.write("--- DISASSEMBLY ---\n");
                    InstructionIterator it = listing.getInstructions(f.getBody(), true);
                    int cnt = 0;
                    while (it.hasNext() && cnt < 1000) {
                        Instruction insn = it.next();
                        w.write(String.format("  0x%08x: %-36s", insn.getAddress().getOffset(), insn.toString()));
                        for (Reference r : insn.getReferencesFrom()) {
                            long dst = r.getToAddress().getOffset();
                            if (symMap.containsKey(dst)) {
                                w.write(" ; -> " + symMap.get(dst));
                            }
                        }
                        w.write("\n");
                        cnt++;
                    }
                } else {
                    w.write("FUNCTION CREATION FAILED\n");
                }
                w.write("\n");
            }
        }
        ifc.dispose();
        println("Wrote decompilation to " + outPath);
    }
}
