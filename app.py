"""
Servidor do Solar Tracker.

O ESP32 envia leituras via HTTP POST para /api/readings.
Os dados são gravados em SQLite e repassados em tempo real ao dashboard via WebSocket (/ws).

Variáveis de ambiente:
    DATABASE  caminho do arquivo SQLite (padrão: ./db.sqlite)
    API_KEY   se definida, o POST exige o cabeçalho "X-API-Key" com esse valor
    PORT      porta HTTP (padrão: 8000)
"""

import os
import sqlite3
from contextlib import asynccontextmanager, closing
from datetime import datetime, timezone
from pathlib import Path
from typing import Optional

from fastapi import Depends, FastAPI, Header, HTTPException, Query, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse
from pydantic import BaseModel, Field, field_validator

BASE_DIR = Path(__file__).resolve().parent
DATABASE = os.getenv("DATABASE", str(BASE_DIR / "db.sqlite"))
API_KEY = os.getenv("API_KEY") or None

COLUMNS = (
    "id", "timestamp",
    "ldr_bl", "ldr_br", "ldr_ur", "ldr_ul",
    "servo_h", "servo_v",
    "current", "voltage", "power",
)

CREATE_TABLE = """
    CREATE TABLE IF NOT EXISTS readings (
        id        INTEGER PRIMARY KEY AUTOINCREMENT,
        timestamp TEXT    NOT NULL,  -- ISO 8601 em UTC
        ldr_bl    REAL    NOT NULL,  -- bottom left
        ldr_br    REAL    NOT NULL,  -- bottom right
        ldr_ur    REAL    NOT NULL,  -- upper right
        ldr_ul    REAL    NOT NULL,  -- upper left
        servo_h   REAL    NOT NULL,  -- servo horizontal, graus
        servo_v   REAL    NOT NULL,  -- servo vertical, graus
        current   REAL,              -- corrente do painel (mA)  - NULL se o INA219 falhou
        voltage   REAL,              -- tensão do painel (V)     - NULL se o INA219 falhou
        power     REAL               -- potência (mW) medida pelo INA219
    )
"""


# ---------------------------------------------------------------------------
# Banco de dados
# ---------------------------------------------------------------------------

def get_conn() -> sqlite3.Connection:
    return sqlite3.connect(DATABASE)


def migrate_v1(conn: sqlite3.Connection):
    """Versão 1 da tabela: current/voltage NOT NULL e sem coluna power. Preserva os dados."""
    cols = {row[1]: row for row in conn.execute("PRAGMA table_info(readings)")}
    if not cols or "power" in cols:
        return
    print("🔧 Migrando tabela readings (v1 -> v2)...")
    conn.execute("ALTER TABLE readings RENAME TO readings_v1")
    conn.execute(CREATE_TABLE)
    conn.execute("""
        INSERT INTO readings (id, timestamp, ldr_bl, ldr_br, ldr_ur, ldr_ul,
                              servo_h, servo_v, current, voltage)
        SELECT id, timestamp, ldr_bl, ldr_br, ldr_ur, ldr_ul,
               servo_h, servo_v, current, voltage
        FROM readings_v1
    """)
    conn.execute("DROP TABLE readings_v1")


def init_db():
    with closing(get_conn()) as conn:
        migrate_v1(conn)
        conn.execute(CREATE_TABLE)
        conn.execute("CREATE INDEX IF NOT EXISTS idx_readings_ts ON readings(timestamp)")
        conn.commit()


def row_to_dict(row) -> dict:
    data = dict(zip(COLUMNS, row))
    # Se o dispositivo não mandou a potência, calcula V * mA = mW
    if data["power"] is None and data["voltage"] is not None and data["current"] is not None:
        data["power"] = round(data["voltage"] * data["current"], 3)
    return data


def save_reading(r: "ReadingIn") -> dict:
    ts = r.timestamp or datetime.now(timezone.utc).isoformat(timespec="seconds")
    values = (ts, r.ldr_bl, r.ldr_br, r.ldr_ur, r.ldr_ul,
              r.servo_h, r.servo_v, r.current, r.voltage, r.power)
    with closing(get_conn()) as conn:
        cur = conn.execute(
            f"INSERT INTO readings ({', '.join(COLUMNS[1:])}) VALUES ({', '.join('?' * len(values))})",
            values,
        )
        conn.commit()
        new_id = cur.lastrowid
    return row_to_dict((new_id, *values))


# ---------------------------------------------------------------------------
# Modelos
# ---------------------------------------------------------------------------

class ReadingIn(BaseModel):
    ldr_bl: float = Field(..., ge=0, le=4095, description="LDR bottom left (ADC 12 bits)")
    ldr_br: float = Field(..., ge=0, le=4095, description="LDR bottom right (ADC 12 bits)")
    ldr_ur: float = Field(..., ge=0, le=4095, description="LDR upper right (ADC 12 bits)")
    ldr_ul: float = Field(..., ge=0, le=4095, description="LDR upper left (ADC 12 bits)")
    servo_h: float = Field(..., ge=0, le=180, description="Posição do servo horizontal (graus)")
    servo_v: float = Field(..., ge=0, le=180, description="Posição do servo vertical (graus)")
    current: Optional[float] = Field(None, description="Corrente do painel (mA). Omitir se o INA219 falhou.")
    voltage: Optional[float] = Field(None, description="Tensão do painel (V). Omitir se o INA219 falhou.")
    power: Optional[float] = Field(None, description="Potência (mW). Se omitida, o servidor calcula V × mA.")
    timestamp: Optional[str] = Field(
        None, description="ISO 8601 (ex.: 2026-11-29T18:00:00Z). Se omitido, usa a hora de chegada (UTC)."
    )

    @field_validator("timestamp")
    @classmethod
    def normalize_timestamp(cls, v: Optional[str]) -> Optional[str]:
        """Converte qualquer ISO 8601 para UTC no formato padrão (mantém a ordenação por texto)."""
        if v is None:
            return None
        try:
            dt = datetime.fromisoformat(v)
        except ValueError:
            raise ValueError("timestamp deve estar em ISO 8601, ex.: 2026-11-29T18:00:00Z")
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt.astimezone(timezone.utc).isoformat(timespec="seconds")

    model_config = {
        "json_schema_extra": {
            "example": {
                "ldr_bl": 2010, "ldr_br": 1985, "ldr_ur": 2150, "ldr_ul": 2120,
                "servo_h": 92, "servo_v": 90,
                "current": 180.5, "voltage": 5.42, "power": 975.3,
                "timestamp": "2026-11-29T18:00:00Z",
            }
        }
    }


def check_api_key(x_api_key: Optional[str] = Header(None)):
    if API_KEY and x_api_key != API_KEY:
        raise HTTPException(status_code=401, detail="X-API-Key inválida ou ausente")


# ---------------------------------------------------------------------------
# WebSocket (substitui o Socket.IO do projeto original)
# ---------------------------------------------------------------------------

class ConnectionManager:
    def __init__(self):
        self.active: set[WebSocket] = set()

    async def connect(self, ws: WebSocket):
        await ws.accept()
        self.active.add(ws)

    def disconnect(self, ws: WebSocket):
        self.active.discard(ws)

    async def broadcast(self, message: dict):
        for ws in list(self.active):
            try:
                await ws.send_json(message)
            except Exception:
                self.disconnect(ws)


manager = ConnectionManager()


# ---------------------------------------------------------------------------
# App
# ---------------------------------------------------------------------------

@asynccontextmanager
async def lifespan(app: FastAPI):
    init_db()
    yield


app = FastAPI(title="Solar Tracker API", version="2.0.0", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=["*"], allow_methods=["*"], allow_headers=["*"])


@app.post("/api/readings", status_code=201, dependencies=[Depends(check_api_key)])
async def create_reading(reading: ReadingIn):
    """Endpoint chamado pelo ESP32."""
    data = save_reading(reading)
    print(f"✅ Leitura salva: {data}")
    await manager.broadcast({"event": "nova_leitura", "data": data})
    return {"status": 1, "data": data}


@app.get("/api/readings")
def list_readings(
    limit: int = Query(100, ge=1, le=5000),
    since: Optional[str] = Query(None, description="Retorna leituras com timestamp >= since (ISO 8601, UTC)"),
):
    """Últimas leituras, da mais antiga para a mais recente."""
    sql = f"SELECT {', '.join(COLUMNS)} FROM readings"
    params: list = []
    if since:
        sql += " WHERE timestamp >= ?"
        params.append(since)
    sql += " ORDER BY timestamp DESC, id DESC LIMIT ?"
    params.append(limit)

    with closing(get_conn()) as conn:
        rows = conn.execute(sql, params).fetchall()

    data = [row_to_dict(r) for r in reversed(rows)]
    return {"status": 1, "count": len(data), "data": data}


@app.get("/api/readings/latest")
def latest_reading():
    with closing(get_conn()) as conn:
        row = conn.execute(
            f"SELECT {', '.join(COLUMNS)} FROM readings ORDER BY timestamp DESC, id DESC LIMIT 1"
        ).fetchone()
    if row is None:
        raise HTTPException(status_code=404, detail="Nenhuma leitura registrada")
    return {"status": 1, "data": row_to_dict(row)}


@app.get("/api/stats")
def stats():
    with closing(get_conn()) as conn:
        row = conn.execute("""
            SELECT COUNT(*),
                   MAX(voltage), AVG(voltage),
                   MAX(current), AVG(current),
                   MAX(COALESCE(power, voltage * current)), AVG(COALESCE(power, voltage * current)),
                   MIN(timestamp), MAX(timestamp)
            FROM readings
        """).fetchone()
    keys = ("count", "voltage_max", "voltage_avg", "current_max", "current_avg",
            "power_max", "power_avg", "first", "last")
    data = {k: (round(v, 3) if isinstance(v, float) else v) for k, v in zip(keys, row)}
    return {"status": 1, "data": data}


@app.websocket("/ws")
async def websocket_endpoint(ws: WebSocket):
    await manager.connect(ws)
    try:
        while True:
            await ws.receive_text()  # mantém a conexão aberta
    except WebSocketDisconnect:
        manager.disconnect(ws)


@app.get("/", include_in_schema=False)
def home():
    return FileResponse(BASE_DIR / "templates" / "index.html")


if __name__ == "__main__":
    import uvicorn

    uvicorn.run("app:app", host="0.0.0.0", port=int(os.getenv("PORT", 8000)), reload=True)
