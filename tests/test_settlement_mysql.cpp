#include <gtest/gtest.h>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <unistd.h>
#include "storage/mysql_client.h"
using namespace miniarena;

class SettlementMysql : public ::testing::Test {
protected:
    MysqlClient client;
    MYSQL* admin = nullptr;
    std::string db;
    bool created = false;
    uint64_t alice = 0, bob = 0;
    int port = 0;
    void SetUp() override {
        const char* configured = std::getenv("MINIARENA_TEST_MYSQL_PORT");
        if (!configured) GTEST_SKIP() << "Use run_mysql_settlement.py to create an isolated database server";
        port = std::stoi(configured);
        ASSERT_NE(port, 3306) << "Refusing default application database port";
        admin = mysql_init(nullptr);
        ASSERT_NE(mysql_real_connect(admin, "127.0.0.1", "root", "", nullptr, port, nullptr, 0), nullptr)
            << mysql_error(admin);
        static int serial = 0;
        db = "miniarena_settlement_test_" + std::to_string(getpid()) + "_" + std::to_string(++serial);
        ASSERT_EQ(mysql_query(admin, ("CREATE DATABASE " + db).c_str()), 0);
        created = true;
        ASSERT_TRUE(client.connect("127.0.0.1", port, "root", "", db));
        ASSERT_TRUE(client.ensureSchema());
        alice = client.createPlayer("alice", "pw"); bob = client.createPlayer("bob", "pw");
        ASSERT_NE(alice, 0); ASSERT_NE(bob, 0);
    }
    void TearDown() override {
        client.close();
        if (created) EXPECT_EQ(mysql_query(admin, ("DROP DATABASE " + db).c_str()), 0);
        if (admin) mysql_close(admin);
    }
    BattleResult result() {
        return {std::string(32, 'a'), 7, 25, {{alice, 1, 0, 7, 0, 1}, {bob, 0, 1, 0, 7, 2}}};
    }
    int count(const std::string& table) {
        auto sql = "SELECT COUNT(*) FROM " + db + "." + table;
        if (mysql_query(admin, sql.c_str()) != 0) return -1;
        auto* rows = mysql_store_result(admin); if (!rows) return -1;
        auto row = mysql_fetch_row(rows); int n = row ? std::stoi(row[0]) : -1;
        mysql_free_result(rows); return n;
    }
};

TEST_F(SettlementMysql, ReplayAfterClientRestartCountsOnceAndRejectsConflict) {
    auto r = result(); EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    client.close(); ASSERT_TRUE(client.connect("127.0.0.1", port, "root", "", db));
    std::reverse(r.players.begin(), r.players.end());
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::AlreadyStored);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 1);
    EXPECT_EQ(client.getPlayer("bob")->total_games, 1);
    EXPECT_EQ(count("battle_matches"), 1); EXPECT_EQ(count("battle_results"), 2);
    r.players[0].kills += 1;
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::Conflict);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 1);
}

TEST_F(SettlementMysql, ForeignKeyFailureRollsBackAllPlayersAndMatchMarker) {
    auto r = result(); r.players[1].player_id = 9999999;
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::RetryableFailure);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 0);
    EXPECT_EQ(count("battle_matches"), 0); EXPECT_EQ(count("battle_results"), 0);
    EXPECT_EQ(client.saveMatchResult(result()), SaveResult::Stored);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 1);
}

TEST_F(SettlementMysql, ConcurrentDuplicateTransactionsHaveOneEffect) {
    auto r = result();
    std::atomic<int> stored{0}, replayed{0}, failed{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) threads.emplace_back([&] {
        mysql_thread_init();
        auto status = client.saveMatchResult(r);
        if (status == SaveResult::Stored) ++stored;
        else if (status == SaveResult::AlreadyStored) ++replayed;
        else ++failed;
        mysql_thread_end();
    });
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(stored, 1); EXPECT_EQ(replayed, 7); EXPECT_EQ(failed, 0);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 1);
    EXPECT_EQ(count("battle_results"), 2);
}

TEST_F(SettlementMysql, DifferentMatchesWithSameRoomCountSeparately) {
    auto r = result(); EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    r.match_id = std::string(32, 'b'); EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 2);
    EXPECT_EQ(count("battle_matches"), 2);
    // Ranking alone is not a PvP/PvE win condition: do not fabricate wins.
    EXPECT_EQ(client.getPlayer("alice")->wins, 0);
}

TEST_F(SettlementMysql, TeamVictoryAndDrawUpdateWinsIdempotently) {
    auto charlie = client.createPlayer("charlie", "pw"); auto dan = client.createPlayer("dan", "pw");
    BattleResult r{std::string(32, 'c'), 7, 1200,
        {{alice, 1, 0, 7, 0, 1, 1, true}, {bob, 0, 1, 0, 7, 2, 2, false},
         {charlie, 0, 0, 0, 0, 1, 1, true}, {dan, 0, 0, 0, 0, 2, 2, false}}, 1, 1, 1, 0, 2};
    ASSERT_TRUE(validResult(r));
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::AlreadyStored);
    EXPECT_EQ(client.getPlayer("alice")->wins, 1); EXPECT_EQ(client.getPlayer("charlie")->wins, 1);
    EXPECT_EQ(client.getPlayer("bob")->wins, 0); EXPECT_EQ(client.getPlayer("dan")->wins, 0);
    EXPECT_EQ(count("battle_mode_results"), 1); EXPECT_EQ(count("battle_team_results"), 4);
    auto conflict = r; conflict.players[0].kills = 0; conflict.players[1].kills = 1;
    conflict.team1_score = 0; conflict.team2_score = 1; conflict.winner_team = 2;
    for (auto& p : conflict.players) { p.won = p.team_id == 2; p.rank = p.won ? 1 : 2; }
    ASSERT_TRUE(validResult(conflict)); EXPECT_EQ(client.saveMatchResult(conflict), SaveResult::Conflict);
    r.match_id = std::string(32, 'd'); r.winner_team = 0; r.team2_score = 1; r.players[1].kills = 1;
    for (auto& p : r.players) { p.won = false; p.rank = 1; }
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    EXPECT_EQ(client.getPlayer("alice")->wins, 1); EXPECT_EQ(client.getPlayer("bob")->wins, 0);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 2);
}

TEST_F(SettlementMysql, TeamMetadataAndWinsRollbackWithPlayerFailure) {
    auto charlie = client.createPlayer("charlie", "pw");
    BattleResult r{std::string(32, 'e'), 7, 1200,
        {{alice, 1, 0, 7, 0, 1, 1, true}, {bob, 0, 1, 0, 7, 2, 2, false},
         {charlie, 0, 0, 0, 0, 1, 1, true}, {9999999, 0, 0, 0, 0, 2, 2, false}}, 1, 1, 1, 0, 2};
    ASSERT_TRUE(validResult(r)); EXPECT_EQ(client.saveMatchResult(r), SaveResult::RetryableFailure);
    EXPECT_EQ(client.getPlayer("alice")->wins, 0); EXPECT_EQ(client.getPlayer("alice")->total_games, 0);
    EXPECT_EQ(count("battle_matches"), 0); EXPECT_EQ(count("battle_results"), 0);
    EXPECT_EQ(count("battle_mode_results"), 0); EXPECT_EQ(count("battle_team_results"), 0);
}

TEST_F(SettlementMysql, PvePartyWinReplayAndLossOnlyWriteHumanAccounts) {
    BattleResult r{std::string(32, 'f'), 8, 100,
        {{alice, 6, 0, 2450, 0, 1, 1, true}, {bob, 0, 1, 0, 1000, 1, 1, true}}, 2, 1, 6, 1, 4};
    ASSERT_TRUE(validResult(r)); EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::AlreadyStored);
    EXPECT_EQ(count("battle_results"), 2); EXPECT_EQ(count("battle_team_results"), 2);
    EXPECT_EQ(client.getPlayer("alice")->wins, 1); EXPECT_EQ(client.getPlayer("bob")->wins, 1);
    r.match_id = std::string(32, '1'); r.winner_team = 2; r.finish_reason = 2;
    for (auto& p : r.players) { p.won = false; p.rank = 2; }
    EXPECT_EQ(client.saveMatchResult(r), SaveResult::Stored);
    EXPECT_EQ(client.getPlayer("alice")->wins, 1); EXPECT_EQ(client.getPlayer("bob")->wins, 1);
    EXPECT_EQ(client.getPlayer("alice")->total_games, 2); EXPECT_EQ(count("battle_results"), 4);
}
