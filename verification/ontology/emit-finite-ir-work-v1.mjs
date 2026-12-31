import { costOracle, workCases } from "./finite-ir-work-oracle-v1.mjs";
const cases = workCases();
if (cases.length !== 1541) throw Error("fixture count");
for (const [id, wire] of cases) {
  const expected = costOracle(wire);
  process.stdout.write([id, expected.work, expected.facts.length, Buffer.from(wire, "ascii").toString("hex"), expected.facts.join(";")].join("\t")+"\n");
}
