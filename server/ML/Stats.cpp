// =============================================================================
// Copyright 2024 Simeon Manolov <s.manolloff@gmail.com>.  All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//    http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
// =============================================================================

#include <boost/chrono/time_point.hpp>
#include <chrono>
#include <random>
#include <cassert>
#include <sqlite3.h>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "Stats.h"
#include "constants/Enumerations.h"

#define _MEASURE_START(IDENT) \
    auto measurement_start_##IDENT = std::chrono::high_resolution_clock::now(); \
    logGlobal->trace("%s: started", measurement_name_##IDENT);

#define MEASURE_START(IDENT) \
    std::string measurement_name_##IDENT = #IDENT; \
    _MEASURE_START(IDENT)

#define MEASURE_START2(IDENT, NAME) \
    auto measurement_name_##IDENT = std::string(#IDENT ": ") + NAME; \
    _MEASURE_START(IDENT)

#define MEASURE_END(IDENT, WARN_MS) { \
    auto measurement_end_##IDENT = std::chrono::high_resolution_clock::now(); \
    std::chrono::duration<float, std::milli> measurement_duration_##IDENT = measurement_end_##IDENT - measurement_start_##IDENT; \
    auto measurement_loglvl_##IDENT = measurement_duration_##IDENT.count() < WARN_MS ? ELogLevel::TRACE : ELogLevel::WARN; \
    logGlobal->log(measurement_loglvl_##IDENT, "%s: took %.0f ms", measurement_name_##IDENT, measurement_duration_##IDENT.count()); \
}


namespace ML {
    void Error(const char* format, ...) {
        constexpr int bufferSize = 2048; // Adjust this size according to your needs
        char buffer[bufferSize];

        va_list args;
        va_start(args, format);
        vsnprintf(buffer, bufferSize, format, args);
        va_end(args);

        logGlobal->error(buffer);
        throw std::runtime_error(buffer);
    }

    // function for executing SQL string literals
    std::pair<int, std::string> TryExecSQL(sqlite3* db, const char* sql) {
        printf("logstats loglevel: %u\n", logGlobal->getEffectiveLevel());
        MEASURE_START2(ExecSQL, sql);
        char* err = nullptr;
        auto rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
        MEASURE_END(ExecSQL, 1000);
        auto errstr = err ? std::string(err) : "";
        sqlite3_free(err);
        return {rc, errstr};
    }

    // function for executing SQL string literals
    void ExecSQL(sqlite3* db, const char* sql) {
        auto [rc, err] = TryExecSQL(db, sql);
        if (rc != SQLITE_OK) {
            std::string error = "dbexec: sqlite3_exec: " + err;
            logGlobal->error(error);
            throw std::runtime_error(error);
        }
    }

    void Stats::withinTransaction(sqlite3* db, bool commit, std::function<void()> func) {
        auto sqlstr = std::string("PRAGMA busy_timeout = ") + std::to_string(timeout);
        ExecSQL(db, sqlstr.c_str());

        while (true) {
            auto [rc, err] = TryExecSQL(db, "BEGIN IMMEDIATE TRANSACTION");
            if (rc == SQLITE_BUSY) {
                logGlobal->warn("Failed to obtain DB lock within %dms, retrying in 5s...", timeout);
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            func();

            if (commit)
                ExecSQL(db, "COMMIT");

            break;
        }
    }

    Stats::Stats(
        std::string dbpath_,
        int side,
        int timeout_,
        int persistfreq_,
        int maxbattles_,
        int npools,
        int poolsize
    ) : dbpath(dbpath_)
      , timeout(timeout_)
      , persistfreq(persistfreq_)
      , maxbattles(maxbattles_)
      , persistcounter(persistfreq_)
    {
        buffer.reserve(std::max(0, std::min(maxbattles, persistfreq)));
        verify(side, npools, poolsize);
    }

    Stats::~Stats()
    {
        if (buffer.empty())
            return;

        try
        {
            dbupdate();
        }
        catch (const std::exception & error)
        {
            logGlobal->error("Failed to persist battle stats during shutdown: %s", error.what());
        }
    }

    void Stats::verify(int side, int npools, int poolsize) {
        sqlite3* db;
        if (sqlite3_open(dbpath.c_str(), &db))
            Error("sqlite3_open: %s", sqlite3_errmsg(db));

        withinTransaction(db, true, [db, side, npools, poolsize] {
            ExecSQL(db,
                "CREATE TABLE IF NOT EXISTS stats_md ("
                "id INTEGER PRIMARY KEY CHECK (id = 1), "
                "side INTEGER NOT NULL, "
                "n_pools INTEGER NOT NULL, "
                "pool_size INTEGER NOT NULL)"
            );
            ExecSQL(db,
                "CREATE TABLE IF NOT EXISTS stats ("
                "id INTEGER PRIMARY KEY, "
                "pool INTEGER NOT NULL, "
                "lhero INTEGER NOT NULL, "
                "rhero INTEGER NOT NULL, "
                "wins INTEGER NOT NULL, "
                "games INTEGER NOT NULL, "
                "UNIQUE (pool, lhero, rhero))"
            );

            sqlite3_stmt* stmt;
            const char* sql = "SELECT side, n_pools, pool_size FROM stats_md WHERE id = 1";
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
                Error("sqlite3_prepare_v2: %s", sqlite3_errmsg(db));

            auto rc = sqlite3_step(stmt);
            if (rc == SQLITE_DONE)
            {
                rc = sqlite3_finalize(stmt);
                if (rc != SQLITE_OK)
                    Error("init: sqlite3_finalize: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));

                sqlite3_stmt* insertStmt;
                const char* insertSql = "INSERT INTO stats_md (id, side, n_pools, pool_size) VALUES (1, ?, ?, ?)";
                if (sqlite3_prepare_v2(db, insertSql, -1, &insertStmt, nullptr) != SQLITE_OK)
                    Error("sqlite3_prepare_v2: %s", sqlite3_errmsg(db));
                sqlite3_bind_int(insertStmt, 1, side);
                sqlite3_bind_int(insertStmt, 2, npools);
                sqlite3_bind_int(insertStmt, 3, poolsize);
                rc = sqlite3_step(insertStmt);
                if (rc != SQLITE_DONE)
                    Error("init: sqlite3_step: bad status: want: %d, have: %d, errmsg: %s", SQLITE_DONE, rc, sqlite3_errmsg(db));
                sqlite3_finalize(insertStmt);
                return;
            }
            else if (rc != SQLITE_ROW)
                Error("init: side check failed: bad status: want: %d, have: %d, errmsg: %s", SQLITE_ROW, rc, sqlite3_errmsg(db));

            auto dbside = sqlite3_column_int(stmt, 0);

            if (dbside != side)
                Error("init: side check failed: side in DB is %d, want: %d", dbside, side);

            auto ndbpools = sqlite3_column_int(stmt, 1);

            if (ndbpools != npools)
                Error("init: npools check failed: pools in DB are %d, want: %d", ndbpools, npools);

            auto dbpoolsize = sqlite3_column_int(stmt, 2);

            if (dbpoolsize != poolsize)
                Error("init: poolsize check failed: poolsize in DB is %d, want: %d", dbpoolsize, poolsize);

            rc = sqlite3_finalize(stmt);
            if (rc != SQLITE_OK)
                Error("init: sqlite3_finalize: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));
        });

        if (sqlite3_close(db))
            Error("sqlite3_close: %s", sqlite3_errmsg(db));
    }

    void Stats::dbupdate() {
        MEASURE_START(dbupdate);
        logGlobal->info("Updating database at %s", dbpath.c_str());

        sqlite3* db;
        if (sqlite3_open(dbpath.c_str(), &db))
            Error("dbupdate: sqlite3_open: %s", sqlite3_errmsg(db));

        try {
            withinTransaction(db, true, [this, db] {
                sqlite3_stmt* stmt;

                const char* sql =
                    "INSERT INTO stats (pool, lhero, rhero, wins, games) "
                    "VALUES (?, ?, ?, ?, ?) "
                    "ON CONFLICT(pool, lhero, rhero) DO UPDATE SET "
                    "wins=stats.wins+excluded.wins, games=stats.games+excluded.games";

                if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
                    Error("sqlite3_prepare_v2: %s", sqlite3_errmsg(db));

                logGlobal->trace("Prepared: %s", sql);

                for (auto &[k, v] : buffer) {
                    auto [pool, lhero, rhero] = k;
                    auto [wins, games] = v;
                    sqlite3_bind_int(stmt, 1, pool);
                    sqlite3_bind_int(stmt, 2, lhero);
                    sqlite3_bind_int(stmt, 3, rhero);
                    sqlite3_bind_int(stmt, 4, wins);
                    sqlite3_bind_int(stmt, 5, games);

                    logGlobal->trace("Bindings: %d %d %d %d %d", wins, games, pool, lhero, rhero);

                    auto rc = sqlite3_step(stmt);
                    if (rc != SQLITE_DONE)
                        Error("sqlite3_step: bad status: want: %d, have: %d, errmsg: %s", SQLITE_DONE, rc, sqlite3_errmsg(db));

                    rc = sqlite3_reset(stmt);
                    if (rc != SQLITE_OK)
                        Error("sqlite3_reset: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));
                }

                auto rc = sqlite3_finalize(stmt);
                if (rc != SQLITE_OK)
                    Error("sqlite3_finalize: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));
                buffer.clear();
            });
        } catch (const std::exception& e) {
            std::cerr << "dbupdate: " << e.what() << std::endl;
            auto rc = sqlite3_close(db);
            if (rc != SQLITE_OK)
                logGlobal->error("sqlite3_close: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));
            throw;
        }

        auto rc = sqlite3_close(db);
        if (rc != SQLITE_OK)
            Error("sqlite3_close: bad status: want: %d, have: %d, errmsg: %s", SQLITE_OK, rc, sqlite3_errmsg(db));

        MEASURE_END(dbupdate, 5000);
    }

    void Stats::dataadd(bool victory, int pool, int heroL, int heroR) {
        logGlobal->debug("Adding data: victory=%d pool=%d heroL=%d heroR=%d", victory, pool, heroL, heroR);
        auto key = std::tuple<int, int, int> {pool, heroL, heroR};
        auto it = buffer.find(key);
        if(it == buffer.end()) {
            buffer.insert({key, {static_cast<int>(victory), 1}});
        } else {
            auto &value = it->second;
            std::get<0>(value) += static_cast<int>(victory);
            std::get<1>(value) += 1;
        }

        logGlobal->trace("persistcounter: %d", persistcounter);
        if (--persistcounter == 0) {
            persistcounter = persistfreq;
            dbupdate();
        }
    }
}
