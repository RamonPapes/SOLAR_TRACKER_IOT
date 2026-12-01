"""
Simulador do ESP32: envia leituras fictícias para o servidor via HTTP POST.
Também consulta o controle (GET /api/device/control) como o firmware: no modo manual os servos
simulados vão para a posição dos sliders do dashboard; no automático, seguem o "sol".

Uso:
    python simulator.py                         # http://localhost:8000, a cada 1 s
    python simulator.py --url https://seu-app.onrender.com --interval 2 --api-key SEGREDO
"""
import argparse
import json
import math
import random
import time
import urllib.request
from datetime import datetime, timezone


def make_reading(t: float, manual: dict | None = None) -> dict:
    # Sol "andando" lentamente; o tracker segue com algum atraso
    # Faixas iguais às do firmware: horizontal 5-175°, vertical 30-150°
    sun_h = 90 + 60 * math.sin(t / 60)
    sun_v = 90 + 40 * math.sin(t / 90)
    if manual:
        servo_h, servo_v = manual["servo_h"], manual["servo_v"]
    else:
        servo_h = round(sun_h + random.uniform(-4, 4))
        servo_v = round(sun_v + random.uniform(-3, 3))

    err_h = sun_h - servo_h  # >0: sol mais à direita
    err_v = sun_v - servo_v  # >0: sol mais acima
    base = 2200 + random.uniform(-60, 60)
    k = 25
    ul = base - k * err_h + k * err_v
    ur = base + k * err_h + k * err_v
    bl = base - k * err_h - k * err_v
    br = base + k * err_h - k * err_v

    alignment = max(0.0, 1 - (abs(err_h) + abs(err_v)) / 30)
    # Painel: até ~6 V e ~210 mA (valores típicos do INA219 no projeto)
    voltage = 5.0 + 1.0 * alignment + random.uniform(-0.05, 0.05)
    current = 120 + 80 * alignment + random.uniform(-5, 5)
    power = voltage * current * random.uniform(0.98, 1.0)

    clamp = lambda v: max(0, min(4095, round(v)))
    return {
        "ldr_bl": clamp(bl), "ldr_br": clamp(br), "ldr_ur": clamp(ur), "ldr_ul": clamp(ul),
        "servo_h": max(5, min(175, servo_h)), "servo_v": max(30, min(150, servo_v)),
        "current": round(current, 2), "voltage": round(voltage, 3), "power": round(power, 2),
        "timestamp": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--url", default="http://localhost:8000")
    p.add_argument("--interval", type=float, default=1.0)
    p.add_argument("--api-key", default=None, help="valor do cabeçalho X-API-Key, se o servidor exigir")
    args = p.parse_args()

    endpoint = args.url.rstrip("/") + "/api/readings"
    print(f"Enviando para {endpoint} (Ctrl+C para parar)")
    headers = {"Content-Type": "application/json"}
    if args.api_key:
        headers["X-API-Key"] = args.api_key
    control_url = args.url.rstrip("/") + "/api/device/control"
    t0 = time.time()
    while True:
        manual = None
        try:
            ctl_req = urllib.request.Request(control_url, headers={"X-API-Key": args.api_key or ""})
            with urllib.request.urlopen(ctl_req, timeout=5) as resp:
                ctl = json.load(resp)
            if ctl.get("mode") == "manual" and ctl.get("servo_h") is not None:
                manual = ctl
        except Exception as e:
            print("Erro ao consultar o controle:", e)
        body = json.dumps(make_reading(time.time() - t0, manual)).encode()
        req = urllib.request.Request(endpoint, data=body, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=5) as resp:
                print(resp.status, body.decode())
        except Exception as e:
            print("Erro:", e)
        time.sleep(args.interval)


if __name__ == "__main__":
    main()
