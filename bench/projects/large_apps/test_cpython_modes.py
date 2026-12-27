"""Offline smoke checks for configure modes, object verification and comparison guards."""
from pathlib import Path
import subprocess as sp
import tempfile
from driver import cpython_mode_evidence, cpython_arm_mode, validate_cpython_modes, recipes

def rejects(fn,*args):
    try:fn(*args)
    except ValueError:return
    raise AssertionError(args)

with tempfile.TemporaryDirectory() as tmp:
    src=Path(tmp);(src/"Python").mkdir()
    basic=recipes("cpython","cc","O3",2)
    assert basic==[["./configure","--without-ensurepip","--disable-test-modules"],["make","-j2","all"]]
    for mode,flags,expected,extra in [
        ("default","#define HAVE_COMPUTED_GOTOS 1","computed-goto",[]),
        ("default","","switch",[]),
        ("computed-goto","#define HAVE_COMPUTED_GOTOS 1\n#define USE_COMPUTED_GOTOS 1","computed-goto",["--with-computed-gotos"]),
        ("switch","#define HAVE_COMPUTED_GOTOS 1\n#define USE_COMPUTED_GOTOS 0","switch",["--without-computed-gotos"]),
        ("tail","#define HAVE_COMPUTED_GOTOS 1\n#define _Py_TAIL_CALL_INTERP 1","tail",["--with-tail-call-interp"]),
    ]:
        (src/"pyconfig.h").write_text(flags+"\n")
        c="void ordinary(void){}"
        if mode=="tail":c+="void _TAIL_CALL_a(void){} void _TAIL_CALL_b(void){}"
        sp.run(["cc","-xc","-c","-","-o",src/"Python/ceval.o"],input=c,text=True,check=True)
        proof=cpython_mode_evidence(src,mode)
        assert proof["effective"]==expected and proof["tail_handler_symbols"]==(2 if mode=="tail" else 0)
        assert recipes("cpython","cc","O3",2,mode)[0]==basic[0]+extra
    (src/"pyconfig.h").write_text("#define HAVE_COMPUTED_GOTOS 1\n")
    rejects(cpython_mode_evidence,src,"default")  # tail symbols with non-tail config
    a={"app":"cpython"};b={"app":"cpython","cpython_interpreter":{"effective":"tail"}}
    assert cpython_arm_mode(a)=="computed-goto"
    assert cpython_arm_mode({"stages":[{"command":["./configure","--without-computed-gotos"]}]})=="switch"
    rejects(validate_cpython_modes,{"reference":a,"candidate":b},False)
    assert validate_cpython_modes({"reference":a,"candidate":b},True)=={"reference":"computed-goto","candidate":"tail"}
    rejects(validate_cpython_modes,{"reference":{"app":"git"}},True)
print("CPython interpreter recipes, config/symbol evidence and comparison guards passed")
