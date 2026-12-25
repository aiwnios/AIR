#!/usr/bin/env python3
"""The self-host audit must cover shared object-library closures exactly."""
import json
from pathlib import Path
import tempfile
import unittest
from self_host_gate import bootstrap_plan

class Plan(unittest.TestCase):
    def fixture(self, root, mutate=None):
        stage=root/"stage0";source=root/"source"
        stage.mkdir();source.mkdir()
        entries=[];groups={}
        for owner,n in (("air",4),("airc23-fe",1),("aircc",2),
                        ("airc23_native_core",4),("airc23_fe_embedded",1)):
            group=[]
            for i in range(n):
                # Both main.c compilations have the same source but different
                # object paths and compile definitions.
                rel="c23/main.c" if owner in ("airc23-fe","airc23_fe_embedded") else f"{owner}/unit{i}.c"
                file=source/rel
                file.parent.mkdir(parents=True,exist_ok=True)
                file.touch()
                obj=f"CMakeFiles/{owner}.dir/{rel}.o"
                flags=["-Dmain=airc23_fe_main"] if owner=="airc23_fe_embedded" else []
                entries.append(dict(directory=str(stage),file=str(file),
                     arguments=["cc",*flags,"-o",obj,"-c",str(file)]))
                group.append(obj)
            groups[owner]=group
        (stage/"compile_commands.json").write_text(json.dumps(entries))
        links={"air":groups["air"][:],
               "airc23-fe":groups["airc23-fe"]+groups["airc23_native_core"],
               "aircc":groups["aircc"]+groups["airc23_fe_embedded"]+groups["airc23_native_core"]}
        if mutate:mutate(links,groups)
        for name,objects in links.items():
            dest=stage/"CMakeFiles"/(name+".dir")/"link.txt"
            dest.parent.mkdir(parents=True,exist_ok=True)
            cmd=("ar qc libair.a "+" ".join(objects) if name=="air"
                 else "cc "+" ".join(objects)+f" -o {name} libair.a -lm")
            dest.write_text(cmd+"\n")
        return stage,source

    def test_shared_core(self):
        with tempfile.TemporaryDirectory() as td:
            stage,source=self.fixture(Path(td))
            units,groups,links=bootstrap_plan(stage,source)
            self.assertEqual(len(units),12)
            self.assertEqual(len(set(groups["aircc"]) & set(groups["airc23-fe"])),4)
            self.assertEqual(set(links),{"aircc","airc23-fe"})
            embedded=[v for v in units.values() if v["target"]=="airc23_fe_embedded"]
            self.assertIn("-Dmain=airc23_fe_main",embedded[0]["flags"])

    def test_reject_incomplete_or_misowned_link(self):
        cases=[
            lambda links,g: links["aircc"].remove(g["airc23_native_core"][0]),
            lambda links,g: links["aircc"].extend(g["airc23_native_core"][:1]),
            lambda links,g: links["airc23-fe"].extend(g["airc23_fe_embedded"]),
            lambda links,g: links["aircc"].extend(g["airc23-fe"]),
            lambda links,g: links["air"].extend(g["aircc"]),
        ]
        for change in cases:
            with self.subTest(case=change),tempfile.TemporaryDirectory() as td:
                stage,source=self.fixture(Path(td),change)
                with self.assertRaises(RuntimeError):
                    bootstrap_plan(stage,source)

if __name__=="__main__":
    unittest.main()
