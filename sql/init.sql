-- gentrack 数据库初始化脚本
-- 数据库: gentrack (PostgreSQL)

-- 用户表
CREATE TABLE IF NOT EXISTS users (
    id SERIAL PRIMARY KEY,
    username VARCHAR(64) UNIQUE NOT NULL,
    password VARCHAR(256) NOT NULL,
    display_name VARCHAR(128),
    email VARCHAR(128),
    phone VARCHAR(32),
    role VARCHAR(32) DEFAULT 'user',
    created_at TIMESTAMP DEFAULT now(),
    updated_at TIMESTAMP DEFAULT now()
);

-- 航线表
CREATE TABLE IF NOT EXISTS routes (
    id SERIAL PRIMARY KEY,
    name VARCHAR(128) NOT NULL,
    description TEXT,
    waypoints JSON NOT NULL,
    user_id INTEGER REFERENCES users(id),
    created_at TIMESTAMP DEFAULT now(),
    updated_at TIMESTAMP DEFAULT now()
);

-- 空域表
CREATE TABLE IF NOT EXISTS airspaces (
    id SERIAL PRIMARY KEY,
    name VARCHAR(128) NOT NULL,
    description TEXT,
    type VARCHAR(32) NOT NULL DEFAULT 'restricted',  -- prohibited=禁飞区, restricted=限制区, danger=危险区
    polygon JSON NOT NULL,              -- [{lat,lon},...] 多边形顶点(不重复闭合点)
    start_time TIMESTAMP NOT NULL,     -- 启用时间
    end_time TIMESTAMP,                 -- 结束时间(NULL=长期有效)
    user_id INTEGER REFERENCES users(id),
    created_at TIMESTAMP DEFAULT now(),
    updated_at TIMESTAMP DEFAULT now()
);
-- 兼容旧库：若表已存在但缺少 type 列，则自动补列
ALTER TABLE airspaces ADD COLUMN IF NOT EXISTS type VARCHAR(32) NOT NULL DEFAULT 'restricted';

-- 飞行器表
CREATE TABLE IF NOT EXISTS aircrafts (
    id SERIAL PRIMARY KEY,
    icao24 VARCHAR(8) UNIQUE NOT NULL,
    callsign VARCHAR(16),
    aircraft_type VARCHAR(32),
    aircraft_category VARCHAR(32) DEFAULT 'fixed_wing',  -- fixed_wing=固定翼, rotary_wing=旋翼
    registration VARCHAR(32),
    max_altitude INTEGER DEFAULT 12000,
    max_speed INTEGER DEFAULT 900,
    user_id INTEGER REFERENCES users(id),
    created_at TIMESTAMP DEFAULT now(),
    updated_at TIMESTAMP DEFAULT now()
);

-- 飞行计划表
CREATE TABLE IF NOT EXISTS flight_plans (
    id SERIAL PRIMARY KEY,
    name VARCHAR(128) NOT NULL,
    aircraft_id INTEGER REFERENCES aircrafts(id),
    route_id INTEGER REFERENCES routes(id),
    start_time TIMESTAMP NOT NULL,
    end_time TIMESTAMP,
    status VARCHAR(32) DEFAULT 'created',
    flight_altitude INTEGER DEFAULT 3000,   -- 飞行高度(米)，不超过飞行器最大高度
    flight_speed INTEGER DEFAULT 200,       -- 飞行速度(m/s)，不超过飞行器最大速度
    direction VARCHAR(16) DEFAULT 'forward', -- 飞行方向：forward 正向(航点1→N)/reverse 反向(航点N→1)
    user_id INTEGER REFERENCES users(id),
    created_at TIMESTAMP DEFAULT now(),
    updated_at TIMESTAMP DEFAULT now()
);

-- 兼容旧库：direction 列缺失时补充(默认正向)
ALTER TABLE flight_plans ADD COLUMN IF NOT EXISTS direction VARCHAR(16) DEFAULT 'forward';

-- ADSB报文表(生成的/send 报文)
CREATE TABLE IF NOT EXISTS adsb_messages (
    id SERIAL PRIMARY KEY,
    flight_plan_id INTEGER REFERENCES flight_plans(id),
    icao24 VARCHAR(8) NOT NULL,
    callsign VARCHAR(16),
    latitude DOUBLE PRECISION,
    longitude DOUBLE PRECISION,
    altitude DOUBLE PRECISION,
    velocity DOUBLE PRECISION,
    heading DOUBLE PRECISION,
    vertical_rate DOUBLE PRECISION,
    timestamp DOUBLE PRECISION NOT NULL,
    raw_message BYTEA,
    direction VARCHAR(16) DEFAULT 'send',
    created_at TIMESTAMP DEFAULT now()
);

-- ADSB报文表(接收的/recv 报文)
CREATE TABLE IF NOT EXISTS adsb_messages_recv (
    id SERIAL PRIMARY KEY,
    icao24 VARCHAR(8) NOT NULL,
    callsign VARCHAR(16),
    latitude DOUBLE PRECISION,
    longitude DOUBLE PRECISION,
    altitude DOUBLE PRECISION,
    velocity DOUBLE PRECISION,
    heading DOUBLE PRECISION,
    vertical_rate DOUBLE PRECISION,
    timestamp DOUBLE PRECISION NOT NULL,
    raw_message BYTEA,
    created_at TIMESTAMP DEFAULT now()
);

-- 预警表
CREATE TABLE IF NOT EXISTS alerts (
    id SERIAL PRIMARY KEY,
    flight_plan_id INTEGER REFERENCES flight_plans(id),
    alert_type VARCHAR(64) NOT NULL,
    severity VARCHAR(16) DEFAULT 'warning',
    message TEXT NOT NULL,
    latitude DOUBLE PRECISION,
    longitude DOUBLE PRECISION,
    altitude DOUBLE PRECISION,
    status VARCHAR(16) DEFAULT 'active',   -- active=活跃 / resolved=已恢复
    created_at TIMESTAMP DEFAULT now(),
    resolved_at TIMESTAMP
);

-- 索引
CREATE INDEX IF NOT EXISTS idx_routes_user ON routes(user_id);
CREATE INDEX IF NOT EXISTS idx_airspaces_user ON airspaces(user_id);
CREATE INDEX IF NOT EXISTS idx_aircrafts_user ON aircrafts(user_id);
CREATE INDEX IF NOT EXISTS idx_flight_plans_user ON flight_plans(user_id);
CREATE INDEX IF NOT EXISTS idx_flight_plans_status ON flight_plans(status);
CREATE INDEX IF NOT EXISTS idx_adsb_messages_icao24 ON adsb_messages(icao24);
CREATE INDEX IF NOT EXISTS idx_adsb_messages_flight_plan ON adsb_messages(flight_plan_id);
CREATE INDEX IF NOT EXISTS idx_adsb_messages_timestamp ON adsb_messages(timestamp);
CREATE INDEX IF NOT EXISTS idx_adsb_messages_recv_icao24 ON adsb_messages_recv(icao24);
CREATE INDEX IF NOT EXISTS idx_adsb_messages_recv_timestamp ON adsb_messages_recv(timestamp);
CREATE INDEX IF NOT EXISTS idx_alerts_flight_plan ON alerts(flight_plan_id);
CREATE INDEX IF NOT EXISTS idx_alerts_severity ON alerts(severity);
