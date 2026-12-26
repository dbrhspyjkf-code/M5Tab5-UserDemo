#!/usr/bin/env python3
"""ZCode 看板导出服务 — Tab5 app_zcode 的数据源 (2026-12-26)。

ZCode 桌面端没有对外开放的任务状态 API (127.0.0.1:47821/56510 是 Electron
内部通信口, 常见路径全 404), 但它的会话状态完整落在本地 SQLite
~/.zcode/cli/db/db.sqlite 里, 且逐次调用明细表实时更新。本服务只读聚合该库,
输出一份精简 JSON 供 Tab5 局域网轮询; 对 ZCode 零侵入 (不装 hook、不改配置)。

状态判定 (全部取自库):
  running  model_usage / tool_usage 有 status='running' 行        → 正在执行
           或本轮未收尾但静默 < WAIT_QUIET_S 秒 (act="gap", 调用间空档)
  waiting  本轮未收尾 (最新 turn_id 在 turn_usage 里没有行), 没有在跑的调用,
           且已静默 >= WAIT_QUIET_S 秒                            → 等待确认/输入
  idle     会话仍挂在活着的 CLI 进程里 (session_runtime_presence), 没有未收尾的轮次
  recent   最近 RECENT_S 秒内结束过轮次的会话 (session.last_outcome)

turn_usage 只在一轮结束时落行, 所以「本轮是否结束」= 最新 turn_id 有无收尾行。
崩溃残留的 running 行靠 presence 的进程存活 (os.kill(pid, 0)) 过滤。

用法 (launchd 常驻, 见同目录 zcode_board_exporter.plist):
  zcode_board_exporter.py
  GET /board    需 token: Authorization: Bearer <t> / X-Board-Token: <t> / ?k=<t>
  GET /healthz  无需 token, 探活
配置 ~/.zcode-board/config.json: {port, bind, token}; 首次启动自动生成随机 token
(0600)。Tab5 侧同一 token 写在 app/apps/app_zcode/secrets.h (gitignored)。
"""
import hmac
import json
import os
import re
import secrets
import socket
import sqlite3
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

CONF_DIR = os.path.expanduser("~/.zcode-board")
CONF_PATH = os.path.join(CONF_DIR, "config.json")
ZCODE_DB = os.path.expanduser("~/.zcode/cli/db/db.sqlite")

RECENT_S = 7 * 86400      # 「最近结束」回看窗口
ACTIVITY_S = 24 * 3600    # running 行只认最近 24 小时 (更早的 = 崩溃残留)
WAIT_QUIET_S = 20         # 本轮未收尾但静默 >= 20s 才算「等待」(两次调用之间的
                          # 客户端处理空档常有 5-15s, 太短会误判并让卡片来回跳)
MAX_LIVE = 12             # running / waiting / idle 各自最多输出条数
MAX_RECENT = 10
MAX_TODO = 16

UUID_RE = re.compile(r"[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}")
SESSION_COLS = (
    "id, title, directory, owner_project_path, task_type, parent_id, "
    "time_updated, last_outcome"
)


def log(msg):
    sys.stderr.write("%s zcode-board: %s\n" % (time.strftime("%F %T"), msg))
    sys.stderr.flush()


def load_conf():
    conf = {"port": 8797, "bind": "0.0.0.0", "token": ""}
    need_save = False
    try:
        with open(CONF_PATH) as f:
            conf.update(json.load(f))
    except FileNotFoundError:
        need_save = True
    except Exception as e:
        log("config 读取失败 (%s), 用缺省端口" % e)
    if not conf.get("token"):
        conf["token"] = secrets.token_hex(16)
        need_save = True
    if need_save:
        try:
            os.makedirs(CONF_DIR, mode=0o700, exist_ok=True)
            fd = os.open(CONF_PATH, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "w") as f:
                json.dump(conf, f, indent=2)
        except Exception as e:
            log("config 写入失败: %s" % e)
    return conf


def now_ms():
    return int(time.time() * 1000)


def project_name(path):
    """工作区目录名; UUID 目录 (ZCode 默认工作区) 没有可读性, 归为「临时工作区」。"""
    if not path:
        return ""
    name = os.path.basename(path.rstrip("/"))
    if UUID_RE.fullmatch(name):
        return "临时工作区"
    return name


def _pid_alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def _live_sessions(db):
    """session_runtime_presence → 仍挂在活进程上的 session_id 集合。
    读不到 (表不存在/被锁) 返回 None = 不过滤。"""
    try:
        rows = db.execute(
            "select session_id, process_id from session_runtime_presence"
        ).fetchall()
    except sqlite3.Error:
        return None
    live = set()
    for sid, pid in rows:
        if pid and _pid_alive(pid):
            live.add(sid)
    return live


def _fmt_hm(ms, now):
    """结束时间的人读格式: 今天只给时分, 今年给月-日 时分。"""
    t = time.localtime(ms / 1000.0)
    n = time.localtime(now / 1000.0)
    if time.strftime("%Y-%m-%d", t) == time.strftime("%Y-%m-%d", n):
        return time.strftime("%H:%M", t)
    if t.tm_year == n.tm_year:
        return time.strftime("%m-%d %H:%M", t)
    return time.strftime("%Y-%m-%d %H:%M", t)


def _turn_start(db, sid, turn_id):
    """本轮起点 = 最近一条用户消息的时间; 取不到回退本轮首个模型请求。"""
    try:
        rows = db.execute(
            "select time_created, data from message "
            "where session_id = ? order by time_created desc limit 40",
            (sid,),
        ).fetchall()
        for created, data in rows:
            try:
                if json.loads(data).get("role") == "user":
                    return created
            except (ValueError, AttributeError):
                continue
    except sqlite3.Error:
        pass
    try:
        r = db.execute(
            "select min(started_at) from model_usage where session_id = ? and turn_id = ?",
            (sid, turn_id),
        ).fetchone()
        return r[0] if r and r[0] else None
    except sqlite3.Error:
        return None


def _todos(db, sid):
    try:
        rows = db.execute(
            "select status, content from todo where session_id = ? order by position",
            (sid,),
        ).fetchall()
    except sqlite3.Error:
        return 0, 0, []
    done = sum(1 for s, _ in rows if s == "completed")
    return done, len(rows), [[s, c] for s, c in rows[:MAX_TODO]]


def _live_entry(db, row, now):
    """一个开着会话的展示字段: 标题/项目/模型/本轮起点/最近活动/清单。"""
    sid, title, directory, owner = row[0], row[1], row[2], row[3]
    e = {
        "id": sid,
        "title": title or "(未命名任务)",
        "project": project_name(owner or directory),
    }
    try:
        m = db.execute(
            "select turn_id, model_id, mode, started_at, completed_at "
            "from model_usage where session_id = ? order by started_at desc limit 1",
            (sid,),
        ).fetchone()
    except sqlite3.Error:
        m = None
    if m:
        turn_id, model, mode, m_start, m_end = m
        if model:
            e["model"] = model
        if mode:
            e["mode"] = mode
        closed = db.execute(
            "select 1 from turn_usage where session_id = ? and turn_id = ?",
            (sid, turn_id),
        ).fetchone()
        e["turn_open"] = 0 if closed else 1
        last = max(m_start, m_end or 0)
        try:
            for x in db.execute(
                "select max(completed_at), max(started_at) from tool_usage "
                "where session_id = ?",
                (sid,),
            ).fetchone():
                if x:
                    last = max(last, x)
        except sqlite3.Error:
            pass
        e["last"] = last
        e["quiet"] = max(0, (now - last) // 1000)
        start = _turn_start(db, sid, turn_id)
        if start:
            e["turn_start"] = start
            e["elapsed"] = max(0, (now - start) // 1000)
    done, total, items = _todos(db, sid)
    if total:
        e["todo_done"], e["todo_total"], e["todos"] = done, total, items
    return e


def _recent_entry(db, row, now):
    sid = row[0]
    item = {
        "id": sid,
        "title": row[1] or "(未命名任务)",
        "project": project_name(row[3] or row[2]),
        "outcome": row[7],
        "ended": row[6],
        "ended_hm": _fmt_hm(row[6], now),
    }
    try:
        # turn_usage 没有 model_id 列: 轮数/累计用时取它, 模型另查 model_usage
        d = db.execute(
            "select count(*), sum(duration_ms) from turn_usage where session_id = ?",
            (sid,),
        ).fetchone()
        if d:
            item["turns"] = d[0]
            item["busy_s"] = (d[1] or 0) // 1000
    except sqlite3.Error:
        pass
    try:
        m = db.execute(
            "select model_id from model_usage where session_id = ? "
            "order by started_at desc limit 1",
            (sid,),
        ).fetchone()
        if m and m[0]:
            item["model"] = m[0]
    except sqlite3.Error:
        pass
    return item


def collect():
    now = now_ms()
    out = {"ok": 1, "now": now, "host": socket.gethostname(),
           "running": [], "waiting": [], "idle": [], "recent": []}
    if not os.path.exists(ZCODE_DB):
        out["nodata"] = 1
        return out
    db = sqlite3.connect("file:" + ZCODE_DB + "?mode=ro", uri=True, timeout=2)
    try:
        since = now - ACTIVITY_S * 1000
        mrun = db.execute(
            "select session_id, started_at from model_usage "
            "where started_at > ? and status = 'running'",
            (since,),
        ).fetchall()
        trun = db.execute(
            "select session_id, tool_name, started_at from tool_usage "
            "where started_at > ? and status = 'running'",
            (since,),
        ).fetchall()
        live = _live_sessions(db)

        sess_sql = "select " + SESSION_COLS + " from session where "
        rows = db.execute(
            sess_sql + "time_updated > ? and time_deleted is null",
            (now - RECENT_S * 1000,),
        ).fetchall()
        sessions = {r[0]: r for r in rows}
        # 在跑但 7 天窗口外的会话 (长期开着的任务) 单独补查
        active = {s for s, _ in mrun} | {s for s, _, _ in trun}
        if live is not None:
            active &= live              # 崩溃残留的 running 行: 进程没了就不算
        for sid in active:
            if sid not in sessions:
                r = db.execute(
                    sess_sql + "id = ? and time_deleted is null", (sid,)
                ).fetchone()
                if r:
                    sessions[sid] = r

        tools_by = {}
        for sid, name, started in trun:
            if sid in active:
                tools_by.setdefault(sid, []).append((name, started))
        model_on = {s for s, _ in mrun if s in active}

        def is_child(sid):
            return sid in sessions and sessions[sid][4] == "subagent_child"

        # 子代理会话并入父任务计数, 不单列
        kids = {}
        for sid in active:
            if not is_child(sid):
                continue
            p = sessions[sid][5]
            if p:
                kids[p] = kids.get(p, 0) + 1
        top_active = [s for s in active if s in sessions and not is_child(s)]

        # 开着但当前没在跑的会话 (子代理不列): waiting / idle
        open_ids = [
            sid for sid in sessions
            if live and sid in live and sid not in active and not is_child(sid)
        ]
        open_ids.sort(key=lambda s: sessions[s][7] or 0, reverse=True)

        running, waiting, idle = [], [], []
        for sid in top_active:
            e = _live_entry(db, sessions[sid], now)
            names = tools_by.get(sid)
            if names:
                e["act"] = "tool"
                e["act_name"] = " + ".join(sorted({n for n, _ in names}))
                e["act_n"] = len(names)
                e["act_since"] = min(t for _, t in names)
            elif sid in model_on:
                e["act"] = "model"
                e["act_since"] = min(t for s, t in mrun if s == sid)
            else:
                e["act"] = "model"     # 刚过 24h 窗口的在跑会话: 至少说明在跑
            if sid in kids:
                e["kids"] = kids[sid]
            running.append(e)
        for sid in open_ids:
            e = _live_entry(db, sessions[sid], now)
            if e.get("turn_open"):
                # 本轮未收尾但没有在跑的调用: 两次模型/工具调用之间常有 >5s 的
                # 客户端处理空档 (2026-12-26 真机日志实锤, 5s 阈值会让卡片在
                # 执行中/等待确认/空闲之间来回跳)。短空档仍算执行中 (act="gap"),
                # 静默满 WAIT_QUIET_S 才判「等待确认」。
                e["act"] = "gap"
                if sid in kids:
                    e["kids"] = kids[sid]
                if e.get("quiet", 0) >= WAIT_QUIET_S:
                    waiting.append(e)
                else:
                    running.append(e)
            else:
                idle.append(e)

        running.sort(key=lambda x: x.get("turn_start") or x.get("act_since") or 0)
        waiting.sort(key=lambda x: x.get("last") or 0, reverse=True)
        out["running"], out["waiting"], out["idle"] = (
            running[:MAX_LIVE], waiting[:MAX_LIVE], idle[:MAX_LIVE])

        on_stage = set(top_active)
        recent = [
            _recent_entry(db, row, now)
            for sid, row in sessions.items()
            if row[7] and row[6] and sid not in on_stage and not is_child(sid)
        ]
        recent.sort(key=lambda x: x["ended"], reverse=True)
        out["recent"] = recent[:MAX_RECENT]
        return out
    finally:
        db.close()


def render():
    return json.dumps(collect(), ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def make_handler(token):
    class Handler(BaseHTTPRequestHandler):
        server_version = "ZCodeBoard/1.0"
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass    # Tab5 轮询频繁, 只在出错时由外层记

        def _send(self, code, body, ctype="application/json; charset=utf-8"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass    # 设备端拿完就断属常态

        def _authed(self, q):
            auth = self.headers.get("Authorization", "")
            cand = ""
            if auth.lower().startswith("bearer "):
                cand = auth[7:].strip()
            elif self.headers.get("X-Board-Token"):
                cand = self.headers["X-Board-Token"].strip()
            elif q.get("k"):
                cand = q["k"][0]
            return bool(cand) and hmac.compare_digest(cand, token)

        def do_GET(self):
            u = urlparse(self.path)
            if u.path == "/healthz":
                self._send(200, b'{"ok":1}')
                return
            if u.path != "/board":
                self._send(404, b'{"ok":0}')
                return
            if not self._authed(parse_qs(u.query)):
                self._send(401, b'{"ok":0,"err":"bad_token"}')
                return
            try:
                self._send(200, render())
            except Exception as e:      # 库被锁/结构变了也不能把服务带崩
                log("collect 失败: %r" % (e,))
                body = json.dumps(
                    {"ok": 0, "err": str(e)}, ensure_ascii=False
                ).encode("utf-8")
                self._send(500, body)

    return Handler


def main():
    conf = load_conf()
    srv = ThreadingHTTPServer(
        (conf["bind"], int(conf["port"])), make_handler(conf["token"]))
    srv.daemon_threads = True
    log("listening on %s:%s (db=%s, conf=%s)"
        % (conf["bind"], conf["port"], ZCODE_DB, CONF_PATH))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
