// Ghidra post-script: decompile every function to <outDir>/fn/<VA>.c and write an
// index of string xrefs so subsystems can be located with plain text search.
//   analyzeHeadless <proj> DFRemaster -process khonsu_Shipping_Steam_x64.exe -noanalysis
//       -scriptPath re -postScript DumpDecomp.java <outDir>
// @category DarkForcesCoop

import java.io.*;
import java.util.*;

import ghidra.app.decompiler.*;
import ghidra.app.decompiler.parallel.*;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.*;
import ghidra.util.task.TaskMonitor;

public class DumpDecomp extends GhidraScript {

    @Override
    public void run() throws Exception {
        File out = new File(getScriptArgs()[0]);
        File fnDir = new File(out, "fn");
        fnDir.mkdirs();

        List<Function> funcs = new ArrayList<>();
        for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
            funcs.add(f);
        }

        Map<Function, List<String>> strRefs = new HashMap<>();
        try (PrintWriter w = new PrintWriter(new File(out, "string_xrefs.tsv"), "UTF-8")) {
            DataIterator it = currentProgram.getListing().getDefinedData(true);
            while (it.hasNext()) {
                Data d = it.next();
                if (!d.hasStringValue()) continue;
                Object v = d.getValue();
                if (v == null) continue;
                String s = v.toString().replace("\n", "\\n").replace("\r", "\\r").replace("\t", " ");
                for (Reference r : getReferencesTo(d.getAddress())) {
                    Function f = getFunctionContaining(r.getFromAddress());
                    w.println(d.getAddress() + "\t" + r.getFromAddress() + "\t"
                        + (f == null ? "-" : f.getEntryPoint().toString()) + "\t" + s);
                    if (f != null) {
                        strRefs.computeIfAbsent(f, k -> new ArrayList<>()).add(s);
                    }
                }
            }
        }

        DecompilerCallback<String> cb = new DecompilerCallback<String>(currentProgram, di -> {
            di.toggleCCode(true);
            di.setSimplificationStyle("decompile");
        }) {
            @Override
            public String process(DecompileResults res, TaskMonitor m) throws Exception {
                Function f = res.getFunction();
                StringBuilder sb = new StringBuilder();
                sb.append("// ").append(f.getEntryPoint()).append(" size=")
                  .append(f.getBody().getNumAddresses()).append('\n');
                sb.append("// callers:");
                for (Function c : f.getCallingFunctions(m)) sb.append(' ').append(c.getName());
                sb.append("\n// callees:");
                for (Function c : f.getCalledFunctions(m)) sb.append(' ').append(c.getName());
                sb.append('\n');
                // data references to this function (vtables / callback registration)
                sb.append("// datarefs:");
                for (Reference r : currentProgram.getReferenceManager().getReferencesTo(f.getEntryPoint())) {
                    if (!r.getReferenceType().isCall()) {
                        Function from = currentProgram.getFunctionManager().getFunctionContaining(r.getFromAddress());
                        sb.append(' ').append(r.getFromAddress());
                        if (from != null) sb.append('(').append(from.getName()).append(')');
                    }
                }
                sb.append('\n');
                if (res.getDecompiledFunction() != null) {
                    sb.append(res.getDecompiledFunction().getC());
                } else {
                    sb.append("// DECOMPILE FAILED: ").append(res.getErrorMessage()).append('\n');
                }
                try (PrintWriter w = new PrintWriter(
                        new File(fnDir, f.getEntryPoint().toString() + ".c"), "UTF-8")) {
                    w.print(sb);
                }
                return null;
            }
        };
        try {
            ParallelDecompiler.decompileFunctions(cb, funcs, monitor);
        } finally {
            cb.dispose();
        }
        println("Decompiled " + funcs.size() + " functions into " + fnDir);
    }
}
