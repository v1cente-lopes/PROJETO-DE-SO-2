#!/usr/bin/env python3
"""Testes automáticos do cloudIST (servidor + cliente reais, via FIFOs).
Uso (a partir da pasta do projeto, depois de fazer make em servidor/ e client/):
    python3 tests/run_tests.py            # todos os testes
    python3 tests/run_tests.py -k timeout # só os que contêm "timeout"
"""
import os, sys, time, signal, shutil, subprocess, tempfile, stat

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SERVER = os.environ.get("SERVER_BIN", os.path.join(ROOT, "servidor", "cloudIST"))
CLIENT = os.environ.get("CLIENT_BIN", os.path.join(ROOT, "client", "client"))
WORK = tempfile.mkdtemp(prefix="cloudist_test_")
FIFO = "/tmp/ci_reg"          # < 40 caracteres (limite do protocolo)
_procs = []
results = []

# ---------- fixtures ----------
def mkscript(name, body):
    p = os.path.join(WORK, name)
    with open(p, "w") as f:
        f.write("#!/bin/bash\n" + body + "\n")
    os.chmod(p, 0o755)
    return p

INPUT = os.path.join(WORK, "input"); os.makedirs(INPUT)
open(os.path.join(INPUT, "data.txt"), "w").write("hello\n")
VM_SHORT = mkscript("vm_short.sh", "sleep 1")
VM_QUICK = mkscript("vm_quick.sh", "exit 0")
VM_LONG = mkscript("vm_long.sh", "sleep 60")
VM_STUBBORN = mkscript("vm_stubborn.sh", "trap '' TERM\nwhile true; do sleep 1; done")

# cpulimit pode não existir: cria um "shim" que só executa o comando a seguir a "--"
BIN = os.path.join(WORK, "bin"); os.makedirs(BIN)
if shutil.which("cpulimit") is None:
    shim = os.path.join(BIN, "cpulimit")
    open(shim, "w").write('#!/bin/bash\nwhile [ "$1" != "--" ]; do shift; done\nshift\nexec "$@"\n')
    os.chmod(shim, 0o755)
ENV = dict(os.environ, PATH=BIN + ":" + os.environ["PATH"])

# ---------- helpers ----------
def start_server(servers=2, ram=4, disk=4, cpu=4, cores=4, maxc=3, fifo=FIFO):
    try: os.unlink(fifo)
    except FileNotFoundError: pass
    p = subprocess.Popen([SERVER, str(servers), str(ram), str(disk), str(cpu), str(cores), str(maxc), fifo],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=ENV, start_new_session=True)
    _procs.append(p)
    for _ in range(50):
        if os.path.exists(fifo): break
        time.sleep(0.05)
    return p

def stop(p):
    if p.poll() is None:
        try: os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError: pass
    p.wait()

def client(cid, lines=None, fifo=FIFO, wait=True, timeout=15):
    """Lança um cliente. Se wait, envia as linhas, espera e devolve (rc, out, err)."""
    req, resp = f"/tmp/ci_rq{cid}", f"/tmp/ci_rs{cid}"
    p = subprocess.Popen([CLIENT, str(cid), req, resp, fifo], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=ENV, start_new_session=True)
    _procs.append(p)
    if not wait: return p
    try:
        out, err = p.communicate("\n".join(lines or []) + "\nQ\n", timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL); out, err = p.communicate()
        return ("TIMEOUT", out, err)
    return (p.returncode, out, err)

def define(name, exe, ram=1, disk=1, cpu=1):
    return f"D {name} {INPUT} {exe} {ram} {disk} {cpu}"

def alive(pid):
    try: os.kill(pid, 0); return True
    except OSError: return False

def pgrep_f(pattern):
    r = subprocess.run(["pgrep", "-f", pattern], capture_output=True, text=True)
    return [int(x) for x in r.stdout.split()]

def test(fn):
    results.append((fn.__name__, fn)); return fn

def check(cond, msg):
    if not cond: raise AssertionError(msg)

# ---------- testes ----------
@test
def t01_connect_banner():
    s = start_server(servers=3, ram=8, disk=16, cpu=2)
    rc, out, err = client(1, [])
    check(rc == 0, f"cliente devolveu {rc}; err={err!r}")
    check("Servers       : 3" in out and "RAM / Server  : 8" in out and "Disk / Server : 16" in out
          and "CPUs / Server : 2.00" in out, "banner com valores errados:\n" + out)
    check(s.poll() is None, "servidor morreu")

@test
def t02_define_ok_e_duplicado():
    start_server()
    rc, out, err = client(1, [define("t1", VM_SHORT), define("t1", VM_SHORT)])
    check("Defined VM t1" in out, "primeiro define devia funcionar:\n" + out)
    check("Error defining VM type t1" in err, "define duplicado devia falhar:\nout=%s\nerr=%s" % (out, err))

@test
def t03_reserve_ok_e_erros():
    start_server(servers=1, ram=2, disk=2, cpu=2)
    rc, out, err = client(1, [define("t1", VM_SHORT, 1, 1, 1), "R r1 5 t1 1 1"])
    check("Reserved r1" in out, "reserva simples devia funcionar:\n" + out + err)
    # tipo desconhecido (sessão nova -> pode reservar)
    rc, out, err = client(2, ["R r2 5 naoexiste 1 1"])
    check("Error making reservation r2" in err, "tipo desconhecido devia falhar:\n" + out + err)
    # excede recursos: 3 VMs de 1GB num servidor de 2GB
    rc, out, err = client(3, [define("t1", VM_SHORT, 1, 1, 1), "R r3 5 t1 3 1"])
    check("Error making reservation r3" in err, "reserva acima da capacidade devia falhar:\n" + out + err)

@test
def t04_execute_e_list():
    start_server()
    p = client(1, wait=False)
    cmds = [define("t1", VM_SHORT), "R r1 30 t1 2 1", "A r1", "L", "E 2500", "L"]
    out, err = p.communicate("\n".join(cmds) + "\nQ\n", timeout=20)
    check("Running reservation r1" in out, "execute falhou:\n" + out + err)
    check(out.count("State: RUNNING") >= 2, "list devia mostrar 2 VMs RUNNING:\n" + out)
    after = out.split("Waiting...")[-1]
    check("VM ID" not in after, "depois de as VMs acabarem, a lista devia estar vazia:\n" + after)

@test
def t05_execute_reserva_inexistente_e_repetida():
    start_server()
    rc, out, err = client(1, [define("t1", VM_SHORT), "A nada", "R r1 30 t1 1 1", "A r1", "A r1"])
    check("Failed to execute reservation nada" in err, "execute de reserva inexistente devia falhar:\n" + err)
    check(err.count("Failed to execute reservation r1") == 1, "segundo execute da mesma reserva devia falhar:\n" + out + err)

@test
def t06_segunda_reserva_na_mesma_sessao():
    start_server()
    rc, out, err = client(1, [define("t1", VM_SHORT), "R r1 30 t1 1 1", "R r2 30 t1 1 1"])
    check("Reserved r1" in out, "r1 devia ser aceite")
    # comportamento atual do código: 1 reserva por sessão. Confirma que é recusada sem estoirar.
    check("Error making reservation r2" in err, "r2 devia ser recusada (1 reserva por sessão):\n" + out + err)

@test
def t07_timeout_envia_sigusr1_e_mata_vms():
    s = start_server()
    p = client(1, wait=False)
    p.stdin.write(define("tl", VM_LONG) + "\nR rt 2 tl 1 1\nA rt\n"); p.stdin.flush()
    time.sleep(1); check(len(pgrep_f("vm_long.sh")) > 0, "a VM devia estar a correr")
    try: p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL); raise AssertionError("cliente não recebeu SIGUSR1 a tempo")
    err = p.stderr.read()
    check("terminated by the server" in err, "mensagem de timeout em falta:\n" + err)
    check(p.returncode == 1, f"cliente devia sair com 1, saiu com {p.returncode}")
    time.sleep(0.5)
    check(len(pgrep_f("vm_long.sh")) == 0, "VM continua viva depois do timeout")

@test
def t08_vm_que_ignora_sigterm_leva_sigkill():
    start_server()
    p = client(1, wait=False)
    p.stdin.write(define("st", VM_STUBBORN) + "\nR rs 1 st 1 1\nA rs\n"); p.stdin.flush()
    t0 = time.time()
    try: p.wait(timeout=12)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL); raise AssertionError("cliente nunca foi avisado")
    dt = time.time() - t0
    check(len(pgrep_f("vm_stubborn.sh")) == 0, "VM teimosa não foi morta com SIGKILL")
    check(2.5 < dt < 6, f"esperado ~1s(timeout)+2s(SIGTERM)+1s, demorou {dt:.1f}s")

@test
def t09_max_clients_bloqueia_o_segundo():
    start_server(maxc=1)
    c1 = client(1, wait=False); time.sleep(0.5)
    c2 = client(2, wait=False); time.sleep(1.5)
    check(c2.poll() is None, "c2 devia estar à espera")
    c2.stdin.write("Q\n"); c2.stdin.flush()
    time.sleep(0.5); check(c2.poll() is None, "c2 não devia ter ligado enquanto c1 está ativo (max_clients=1)")
    c1.stdin.write("Q\n"); c1.stdin.flush(); c1.wait(timeout=5)
    try: c2.wait(timeout=8)
    except subprocess.TimeoutExpired:
        os.killpg(c2.pid, signal.SIGKILL); raise AssertionError("c2 nunca foi atendido depois de c1 sair")
    check(c2.returncode == 0, f"c2 saiu com {c2.returncode}")

@test
def t10_cliente_morto_com_kill9():
    s = start_server(servers=1, ram=1, disk=1, cpu=1, maxc=2)
    p = client(1, wait=False)
    p.stdin.write(define("t1", VM_SHORT, 1, 1, 1) + "\nR rx 30 t1 1 1\n"); p.stdin.flush(); time.sleep(1)
    os.killpg(p.pid, signal.SIGKILL); p.wait(); time.sleep(1)
    check(s.poll() is None, "servidor morreu quando o cliente foi morto")
    # os recursos da reserva pendente têm de ter sido libertados
    rc, out, err = client(2, [define("t1", VM_SHORT, 1, 1, 1), "R ry 30 t1 1 1"])
    check("Reserved ry" in out, "recursos não foram libertados após cliente morto:\n" + out + err)

@test
def t11_argumentos_invalidos_do_servidor():
    for args in (["1", "2", "3"], ["x", "1", "1", "1", "1", "1", "/tmp/ci_x"],
                 ["1", "1", "1", "1", "0", "1", "/tmp/ci_x"], ["1", "1", "1", "1", "1", "0", "/tmp/ci_x"],
                 ["1", "1", "1", "1", "1", "1", "/tmp/" + "a" * 60]):
        r = subprocess.run([SERVER] + args, capture_output=True, timeout=5)
        check(r.returncode == 1, f"args {args} deviam dar erro (rc=1), rc={r.returncode}")

@test
def t12_cliente_sem_servidor():
    try: os.unlink("/tmp/ci_nao_existe")
    except FileNotFoundError: pass
    rc, out, err = client(1, [], fifo="/tmp/ci_nao_existe", timeout=5)
    check(rc == 1, f"cliente devia sair com 1, saiu com {rc}")
    check(not os.path.exists("/tmp/ci_rq1") and not os.path.exists("/tmp/ci_rs1"), "FIFOs do cliente ficaram por apagar")

@test
def t13_nomes_de_fifo_demasiado_longos():
    start_server()
    long = "/tmp/" + "x" * 50
    p = subprocess.run([CLIENT, "1", long, "/tmp/ci_rs1", FIFO], input="Q\n", capture_output=True, text=True, timeout=5, env=ENV)
    check(p.returncode == 1, "nome de FIFO > 40 devia ser recusado")

@test
def t14_muitos_clientes_em_simultaneo():
    s = start_server(servers=4, ram=8, disk=8, cpu=8, maxc=4)
    ps = []
    for i in range(1, 13):
        p = client(i, wait=False); ps.append(p)
        p.stdin.write(define(f"t{i}", VM_QUICK) + f"\nR r{i} 20 t{i} 1 {i % 4 + 1}\nA r{i}\nL\nE 300\nQ\n"); p.stdin.flush()
    bad = []
    for i, p in enumerate(ps, 1):
        try: p.wait(timeout=40)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL); bad.append(f"cliente {i} bloqueou")
            continue
        if p.returncode != 0: bad.append(f"cliente {i} rc={p.returncode}")
    check(not bad, "; ".join(bad))
    check(s.poll() is None, "servidor morreu")

@test
def t15_sem_fugas_de_descritores():
    s = start_server(maxc=2)
    time.sleep(0.3)
    n0 = len(os.listdir(f"/proc/{s.pid}/fd"))
    for i in range(40):
        rc, _, _ = client(1, [])
        check(rc == 0, f"ligação {i} falhou (rc={rc})")
    time.sleep(0.5)
    n1 = len(os.listdir(f"/proc/{s.pid}/fd"))
    check(n1 <= n0 + 1, f"fugas de fds no servidor: {n0} -> {n1}")

@test
def t16_cliente_com_ficheiro_conf():
    start_server()
    conf = os.path.join(WORK, "cmds.conf")
    open(conf, "w").write(define("t1", VM_SHORT) + "\nR r1 30 t1 1 1\nA r1\nL\n")
    r = subprocess.run([CLIENT, "1", "/tmp/ci_rq1", "/tmp/ci_rs1", FIFO, conf], capture_output=True, text=True, timeout=15, env=ENV)
    check(r.returncode == 0, f"rc={r.returncode} err={r.stderr}")
    check("Running reservation r1" in r.stdout and "State: RUNNING" in r.stdout, "output inesperado:\n" + r.stdout)

@test
def t17_comandos_invalidos_nao_estoiram_o_servidor():
    s = start_server()
    rc, out, err = client(1, ["X", "D so_um_arg", "R r1", "R r1 abc t 1 0", "A", "E", "D a b c d e f", "L"])
    check(s.poll() is None, "servidor morreu com comandos inválidos")
    check(rc == 0, f"cliente devia terminar bem (rc={rc})\n{out}\n{err}")

@test
def t18_output_do_list_sem_lixo_de_debug():
    start_server()
    rc, out, err = client(1, [define("t1", VM_SHORT), "R r1 30 t1 1 1", "A r1", "L"])
    check("show list" not in out, "sobrou um printf de debug ('show list') depois do L")

@test
def t19_reserva_com_32_itens_e_33_itens():
    start_server(servers=1, ram=64, disk=64, cpu=64, cores=64, maxc=2)
    pairs32 = " ".join(f"t1 1 1" for _ in range(32))
    rc, out, err = client(1, [define("t1", VM_QUICK, 1, 1, 1), f"R big 30 {pairs32}"])
    check("Reserved big" in out, "32 itens devia funcionar:\n" + out + err)
    pairs33 = " ".join(f"t1 1 1" for _ in range(33))
    rc, out, err = client(2, [define("t1", VM_QUICK, 1, 1, 1), f"R big2 30 {pairs33}"])
    check("Reserved big2" not in out, "33 itens não devia ser aceite:\n" + out + err)

@test
def t20_servidor_recupera_de_pedido_de_connect_truncado():
    s = start_server()
    fd = os.open(FIFO, os.O_WRONLY); os.write(fd, bytes([1]) + b"lixo"); os.close(fd)   # connect incompleto
    time.sleep(0.5)
    rc, out, err = client(1, [], timeout=8)
    check(rc == 0, f"depois de um connect truncado o servidor deixou de atender (rc={rc})")

@test
def t21_list_so_mostra_vms_do_proprio_cliente():
    start_server(maxc=3)
    a = client(1, wait=False)
    a.stdin.write(define("ta", VM_LONG) + "\nR ra 60 ta 1 1\nA ra\n"); a.stdin.flush(); time.sleep(1)
    rc, out, err = client(2, [define("tb", VM_LONG), "R rb 60 tb 1 1", "A rb", "L"])
    os.killpg(a.pid, signal.SIGKILL)
    vm_lines = [l for l in out.splitlines() if "VM ID" in l]
    check(len(vm_lines) >= 1, "o cliente 2 devia ver a(s) sua(s) VM(s):\n" + out)
    check(all("VM Type: tb" in l for l in vm_lines),
          "L mostra VMs de OUTROS clientes (api.h diz 'lists all the vms of the client'):\n" + "\n".join(vm_lines))

# ---------- runner ----------
def cleanup():
    for p in _procs:
        if p.poll() is None:
            try: os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError: pass
    subprocess.run("rm -f /tmp/ci_rq* /tmp/ci_rs* /tmp/ci_reg /tmp/ci_x; rm -rf /tmp/CloudIST-59", shell=True)
    subprocess.run("pkill -f vm_long.sh; pkill -f vm_stubborn.sh; true", shell=True)
    _procs.clear()

def main():
    pat = sys.argv[2] if len(sys.argv) > 2 and sys.argv[1] == "-k" else ""
    for p in (SERVER, CLIENT):
        if not os.path.exists(p): sys.exit(f"Falta compilar: {p}  (corre 'make' em servidor/ e client/)")
    failed = 0
    for name, fn in results:
        if pat and pat not in name: continue
        cleanup()
        t0 = time.time()
        try:
            fn(); print(f"PASS  {name}  ({time.time()-t0:.1f}s)")
        except Exception as e:
            failed += 1; print(f"FAIL  {name}  ({time.time()-t0:.1f}s)\n      " + str(e).replace("\n", "\n      "))
        sys.stdout.flush()
    cleanup(); shutil.rmtree(WORK, ignore_errors=True)
    print(f"\n{len([1 for n,_ in results if pat in n])-failed} passaram, {failed} falharam")
    sys.exit(1 if failed else 0)

if __name__ == "__main__":
    main()
