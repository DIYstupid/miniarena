#include "mysql_client.h"
#include <spdlog/spdlog.h>
#include <cstring>
#include <sstream>

namespace miniarena {

MysqlClient::~MysqlClient() {
    close();
}

MYSQL* MysqlClient::createConnection(const std::string& host, int port,
                                      const std::string& user, const std::string& pass,
                                      const std::string& db) {
    MYSQL* conn = mysql_init(nullptr);
    if (!conn) {
        spdlog::error("mysql_init failed");
        return nullptr;
    }
    bool reconnect = 1;
    mysql_options(conn, MYSQL_OPT_RECONNECT, &reconnect);
    if (!mysql_real_connect(conn, host.c_str(), user.c_str(), pass.c_str(),
                            db.c_str(), port, nullptr, 0)) {
        spdlog::error("mysql_real_connect failed: {}", mysql_error(conn));
        mysql_close(conn);
        return nullptr;
    }
    return conn;
}

void MysqlClient::destroyConnection(MYSQL* conn) {
    if (conn) mysql_close(conn);
}

bool MysqlClient::connect(const std::string& host, int port,
                           const std::string& user, const std::string& pass,
                           const std::string& db, int pool_size) {
    host_ = host;
    port_ = port;
    user_ = user;
    pass_ = pass;
    db_   = db;
    pool_size_ = pool_size;

    try {
        pool_ = std::make_unique<ConnectionPool<MYSQL*>>(
            pool_size_,
            [this] { return createConnection(host_, port_, user_, pass_, db_); },
            destroyConnection);
        connected_ = true;
        spdlog::info("MySQL pool: {} connections to {}:{}/{}", pool_size_, host_, port_, db_);
        return true;
    } catch (const std::exception& e) {
        spdlog::error("MySQL pool creation failed: {}", e.what());
        return false;
    }
}

void MysqlClient::close() {
    connected_ = false;
    pool_.reset();
}

bool MysqlClient::isConnected() const noexcept {
    return connected_;
}

bool MysqlClient::execute(const std::string& sql) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    if (mysql_query(conn, sql.c_str()) != 0) {
        spdlog::error("MySQL query failed: {} — SQL: {}", mysql_error(conn), sql);
        return false;
    }
    if (auto* result = mysql_store_result(conn)) mysql_free_result(result);
    return mysql_field_count(conn) == 0 || mysql_errno(conn) == 0;
}

std::string MysqlClient::escape(const std::string& str) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    std::string out(str.size() * 2 + 1, '\0');
    size_t len = mysql_real_escape_string(conn, out.data(), str.c_str(), str.size());
    out.resize(len);
    return out;
}

std::optional<PlayerRecord> MysqlClient::getPlayer(const std::string& username) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;

    std::string escaped(username.size() * 2 + 1, '\0');
    size_t len = mysql_real_escape_string(conn, escaped.data(), username.c_str(), username.size());
    escaped.resize(len);

    std::string sql = "SELECT id, username, password, rating, total_games, wins "
                      "FROM players WHERE username='" + escaped + "'";
    if (mysql_query(conn, sql.c_str()) != 0) {
        spdlog::error("getPlayer query failed: {}", mysql_error(conn));
        return std::nullopt;
    }
    MYSQL_RES* result = mysql_store_result(conn);
    if (!result) return std::nullopt;
    MYSQL_ROW row = mysql_fetch_row(result);
    if (!row) { mysql_free_result(result); return std::nullopt; }
    PlayerRecord p;
    p.id            = row[0] ? std::stoull(row[0]) : 0;
    p.username      = row[1] ? row[1] : "";
    p.password_hash = row[2] ? row[2] : "";
    p.rating        = row[3] ? std::stoi(row[3]) : 1000;
    p.total_games   = row[4] ? std::stoi(row[4]) : 0;
    p.wins          = row[5] ? std::stoi(row[5]) : 0;
    mysql_free_result(result);
    return p;
}

uint64_t MysqlClient::createPlayer(const std::string& username,
                                    const std::string& password_hash) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;

    std::string eu(username.size() * 2 + 1, '\0');
    std::string ep(password_hash.size() * 2 + 1, '\0');
    size_t lu = mysql_real_escape_string(conn, eu.data(), username.c_str(), username.size());
    size_t lp = mysql_real_escape_string(conn, ep.data(), password_hash.c_str(), password_hash.size());
    eu.resize(lu); ep.resize(lp);
    std::string sql = "INSERT INTO players (username, password) VALUES ('" + eu + "', '" + ep + "')";
    if (mysql_query(conn, sql.c_str()) != 0) {
        spdlog::error("createPlayer failed: {}", mysql_error(conn));
        return 0;
    }
    return mysql_insert_id(conn);
}

void MysqlClient::recordLogin(uint64_t player_id) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    std::string sql = "INSERT INTO login_records (player_id) VALUES (" + std::to_string(player_id) + ")";
    mysql_query(conn, sql.c_str());  // best-effort, ignore errors
}

void MysqlClient::saveBattleResult(uint64_t player_id, uint64_t room_id,
                                    int kills, int deaths, int damage_dealt,
                                    int damage_taken, int rank) {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    std::ostringstream oss;
    oss << "INSERT INTO battle_records "
        << "(player_id, room_id, kills, deaths, damage_dealt, damage_taken, `rank`) "
        << "VALUES (" << player_id << ", " << room_id << ", "
        << kills << ", " << deaths << ", " << damage_dealt << ", "
        << damage_taken << ", " << rank << ")";
    mysql_query(conn, oss.str().c_str());  // best-effort
}

SaveResult MysqlClient::saveMatchResult(const BattleResult& result) {
    if (!validResult(result)) return SaveResult::Conflict;
    if (!pool_ || !connected_) return SaveResult::RetryableFailure;
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    // Reconnect is allowed only before the transaction, never midway through it.
    if (mysql_ping(conn) != 0) return SaveResult::RetryableFailure;
    bool reconnect = false;
    mysql_options(conn, MYSQL_OPT_RECONNECT, &reconnect);
    struct Transaction {
        MYSQL* conn;
        ~Transaction() {
            mysql_rollback(conn);
            bool reconnect = true;
            mysql_options(conn, MYSQL_OPT_RECONNECT, &reconnect);
        }
    } transaction{conn};
    auto query = [&](const std::string& sql) { return mysql_query(conn, sql.c_str()) == 0; };
    if (!query("START TRANSACTION")) return SaveResult::RetryableFailure;
    const auto payload = canonicalResult(result); // Validated numeric-only representation.
    std::string insert = "INSERT INTO battle_matches(match_id,room_id,ticks,result_payload) VALUES ('" +
        result.match_id + "'," + std::to_string(result.room_id) + "," + std::to_string(result.ticks) + ",'" + payload + "')";
    if (!query(insert)) {
        if (mysql_errno(conn) != 1062) return SaveResult::RetryableFailure;
        if (!query("SELECT result_payload FROM battle_matches WHERE match_id='" + result.match_id + "'"))
            return SaveResult::RetryableFailure;
        auto* rows = mysql_store_result(conn);
        if (!rows) return SaveResult::RetryableFailure;
        auto row = mysql_fetch_row(rows);
        bool equal = row && row[0] && payload == row[0];
        mysql_free_result(rows);
        return equal ? SaveResult::AlreadyStored : SaveResult::Conflict;
    }
    if (result.mode != 0) {
        std::ostringstream metadata;
        metadata << "INSERT INTO battle_mode_results(match_id,mode,winner_team,team1_score,team2_score,finish_reason) VALUES ('"
                 << result.match_id << "'," << result.mode << ',' << result.winner_team << ','
                 << result.team1_score << ',' << result.team2_score << ',' << result.finish_reason << ')';
        if (!query(metadata.str())) return SaveResult::RetryableFailure;
    }
    for (const auto& p : result.players) {
        std::ostringstream sql;
        sql << "INSERT INTO battle_results(match_id,player_id,kills,deaths,damage_dealt,damage_taken,`rank`) VALUES ('"
            << result.match_id << "'," << p.player_id << ',' << p.kills << ',' << p.deaths << ','
            << p.damage_dealt << ',' << p.damage_taken << ',' << p.rank << ')';
        if (!query(sql.str())) return SaveResult::RetryableFailure;
        if (result.mode != 0) {
            std::ostringstream team;
            team << "INSERT INTO battle_team_results(match_id,player_id,team_id,won) VALUES ('"
                 << result.match_id << "'," << p.player_id << ',' << p.team_id << ',' << p.won << ')';
            if (!query(team.str())) return SaveResult::RetryableFailure;
        }
        if (!query("UPDATE players SET total_games=total_games+1,wins=wins+" + std::to_string(p.won ? 1 : 0) +
                   " WHERE id=" + std::to_string(p.player_id)) ||
            mysql_affected_rows(conn) != 1) return SaveResult::RetryableFailure;
    }
    // Commit outcome may be unknown on network loss; replaying the SAME ID/result
    // resolves that ambiguity through the unique match row and payload comparison.
    if (mysql_commit(conn) != 0) return SaveResult::RetryableFailure;
    return SaveResult::Stored;
}

bool MysqlClient::ensureSchema() {
    auto guard = pool_->borrow();
    MYSQL* conn = *guard;
    const char* schemas[] = {
        R"(CREATE TABLE IF NOT EXISTS players (
            id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
            username VARCHAR(64) NOT NULL UNIQUE,
            password VARCHAR(128) NOT NULL DEFAULT '',
            rating INT DEFAULT 1000,
            total_games INT DEFAULT 0,
            wins INT DEFAULT 0,
            created_at DATETIME DEFAULT CURRENT_TIMESTAMP
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS login_records (
            id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
            player_id BIGINT UNSIGNED NOT NULL,
            login_time DATETIME DEFAULT CURRENT_TIMESTAMP,
            FOREIGN KEY (player_id) REFERENCES players(id)
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS battle_records (
            id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
            player_id BIGINT UNSIGNED NOT NULL,
            room_id BIGINT UNSIGNED NOT NULL,
            kills INT DEFAULT 0,
            deaths INT DEFAULT 0,
            damage_dealt INT DEFAULT 0,
            damage_taken INT DEFAULT 0,
            `rank` INT DEFAULT 0,
            created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
            FOREIGN KEY (player_id) REFERENCES players(id)
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS battle_matches (
            match_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
            room_id BIGINT UNSIGNED NOT NULL,
            ticks BIGINT UNSIGNED NOT NULL,
            result_payload LONGTEXT NOT NULL,
            created_at DATETIME DEFAULT CURRENT_TIMESTAMP
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS battle_results (
            match_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
            player_id BIGINT UNSIGNED NOT NULL,
            kills INT NOT NULL, deaths INT NOT NULL,
            damage_dealt INT NOT NULL, damage_taken INT NOT NULL, `rank` INT NOT NULL,
            PRIMARY KEY (match_id, player_id),
            FOREIGN KEY (match_id) REFERENCES battle_matches(match_id),
            FOREIGN KEY (player_id) REFERENCES players(id)
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS battle_mode_results (
            match_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
            mode INT NOT NULL, winner_team INT NOT NULL,
            team1_score INT NOT NULL, team2_score INT NOT NULL, finish_reason INT NOT NULL,
            FOREIGN KEY (match_id) REFERENCES battle_matches(match_id)
        ) ENGINE=InnoDB)",
        R"(CREATE TABLE IF NOT EXISTS battle_team_results (
            match_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
            player_id BIGINT UNSIGNED NOT NULL, team_id INT NOT NULL, won BOOLEAN NOT NULL,
            PRIMARY KEY (match_id, player_id),
            FOREIGN KEY (match_id, player_id) REFERENCES battle_results(match_id, player_id)
        ) ENGINE=InnoDB)",
    };
    for (auto* s : schemas) {
        if (mysql_query(conn, s) != 0) {
            spdlog::error("Schema initialization failed: {}", mysql_error(conn));
            return false;
        }
    }
    if (mysql_query(conn, "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema=DATABASE() "
                         "AND table_name IN ('players','battle_matches','battle_results','battle_mode_results','battle_team_results') AND engine='InnoDB'") != 0)
        return false;
    auto* result = mysql_store_result(conn);
    if (!result) return false;
    auto row = mysql_fetch_row(result);
    bool transactional = row && row[0] && std::string(row[0]) == "5";
    mysql_free_result(result);
    return transactional;
}

}  // namespace miniarena
