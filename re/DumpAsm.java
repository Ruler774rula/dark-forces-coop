// Ghidra post-script: write a plain listing (address, bytes, instruction) for every
// function to <outDir>/asm/<VA>.s. Used to confirm Win64 argument registers where
// the decompiler drops or invents parameters.
// @category DarkForcesCoop

import java.io.*;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.Reference;

public class DumpAsm extends GhidraScript {

    @Override
    public void run() throws Exception {
        File dir = new File(getScriptArgs()[0], "asm");
        dir.mkdirs();
        Listing listing = currentProgram.getListing();
        for (Function f : currentProgram.getFunctionManager().getFunctions(true)) {
            try (PrintWriter w = new PrintWriter(new File(dir, f.getEntryPoint().toString() + ".s"), "UTF-8")) {
                InstructionIterator it = listing.getInstructions(f.getBody(), true);
                while (it.hasNext()) {
                    Instruction i = it.next();
                    StringBuilder bytes = new StringBuilder();
                    for (byte b : i.getBytes()) bytes.append(String.format("%02x", b & 0xff));
                    String extra = "";
                    for (Reference r : i.getReferencesFrom()) {
                        if (r.getReferenceType().isData() || r.getReferenceType().isCall()) {
                            extra += " ;" + r.getToAddress();
                        }
                    }
                    w.printf("%s %-22s %s%s%n", i.getAddress(), bytes, i.toString(), extra);
                }
            }
        }
    }
}
