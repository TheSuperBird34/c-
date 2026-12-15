#include "httplib.h"
#include "CPRecommender.h"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace std;
using json = nlohmann::json;

namespace {

void sendJson(httplib::Response& res, int status, const json& body) {
    res.status = status;
    // error_handler replace: khong bao gio nem ngoai le vi chuoi UTF-8 loi
    res.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace),
                    "application/json; charset=utf-8");
}

void sendError(httplib::Response& res, int status, const string& msg) {
    sendJson(res, status, json{{"error", msg}});
}

bool validHandle(const string& h) {
    if (h.empty() || h.size() > 24) return false;
    for (unsigned char c : h) {
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}

int httpCodeFor(AnalyzeStatus st) {
    switch (st) {
        case AnalyzeStatus::NotFound: return 404;
        case AnalyzeStatus::RateLimited: return 429;
        case AnalyzeStatus::NetworkError: return 502;
        default: return 502;
    }
}

double round1(double v) { return std::round(v * 10.0) / 10.0; }
double round3(double v) { return std::round(v * 1000.0) / 1000.0; }

}  // namespace

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_ALL);  // khoi tao 1 lan, truoc khi co nhieu luong

    // Mac dinh chi nghe 127.0.0.1 (tunnel van hoat dong). Them --public de mo ra mang LAN.
    bool publicBind = (argc > 1 && string(argv[1]) == "--public");

    // Kho bai: nap 1 lan, sau do CHI DOC => dung chung giua cac luong khong can khoa
    CPRecommender app;
    if (!app.loadProblemPool()) {
        cerr << "Khong the tai du lieu Codeforces!" << endl;
        return 1;
    }
    const CPRecommender& shared = app;

    httplib::Server svr;

    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        ifstream file("index.html", ios::binary);
        if (!file.is_open()) {
            res.status = 500;
            res.set_content("Khong tim thay index.html (hay chay web_app.exe trong thu muc chua file nay).",
                            "text/plain; charset=utf-8");
            return;
        }
        stringstream buffer;
        buffer << file.rdbuf();
        res.set_content(buffer.str(), "text/html; charset=utf-8");
    });

    svr.Get("/api/analyze", [&shared](const httplib::Request& req, httplib::Response& res) {
        try {
            // ---- 1. Kiem tra dau vao ----
            string handle = req.has_param("handle") ? req.get_param_value("handle") : "";
            if (!validHandle(handle)) {
                sendError(res, 400, "Handle không hợp lệ (chỉ gồm chữ, số, '_', '-', '.', tối đa 24 ký tự).");
                return;
            }

            int userRating = 0;  // 0 = tu lay tu Codeforces
            if (req.has_param("rating")) {
                string r = req.get_param_value("rating");
                if (!r.empty()) {
                    if (r.size() > 4 || r.find_first_not_of("0123456789") != string::npos) {
                        sendError(res, 400, "Rating phải là số nguyên từ 0 đến 4000.");
                        return;
                    }
                    userRating = stoi(r);
                    if (userRating > 4000) {
                        sendError(res, 400, "Rating phải là số nguyên từ 0 đến 4000.");
                        return;
                    }
                }
            }

            // ---- 2. Lay du lieu nguoi dung (moi request co UserProfile rieng) ----
            auto t0 = chrono::steady_clock::now();
            UserProfile profile;
            AnalyzeResult ar = shared.analyzeUser(handle, profile);
            if (ar.status != AnalyzeStatus::Ok) {
                sendError(res, httpCodeFor(ar.status), ar.message);
                return;
            }

            int rating = 800;
            string ratingSource = "default";
            if (userRating > 0) {
                rating = max(800, userRating);
                ratingSource = "user";
            } else {
                int cfRating = shared.fetchUserRating(handle);
                if (cfRating > 0) {
                    rating = max(800, cfRating);
                    ratingSource = "codeforces";
                }
            }
            auto t1 = chrono::steady_clock::now();

            // ---- 3. Tinh diem yeu + de xuat cho tung chu de trong Top 5 ----
            vector<TagStat> weakTags = shared.getWeakestTags(profile, rating, 5);

            json out;
            out["handle"] = handle;
            out["solvedCount"] = profile.solvedCount();
            out["rating"] = rating;
            out["ratingSource"] = ratingSource;
            out["weakTags"] = json::array();
            out["recommendations"] = json::object();  // tag -> danh sach bai

            for (const auto& t : weakTags) {
                out["weakTags"].push_back({
                    {"tag", t.tagName},
                    {"solved", t.solvedCount},
                    {"total", t.totalInPool},
                    {"avgRating", static_cast<int>(std::round(t.avgRating))},
                    {"wrong", t.wrongAttempts},
                    {"coverage", round3(t.coverage)},
                    {"gap", round3(t.gap)},
                    {"fail", round3(t.failRate)},
                    {"level", round3(t.level)},
                    {"score", round1(t.weaknessScore)}
                });

                json list = json::array();
                for (const auto& p : shared.recommendProblems(profile, rating, t.tagName, 6)) {
                    // id dang "<contestId><index>", index co the chua so (A1, B2, ...)
                    size_t pos = p.id.find_first_not_of("0123456789");
                    string contestId = p.id.substr(0, pos);
                    string index = (pos == string::npos) ? "" : p.id.substr(pos);
                    list.push_back({
                        {"id", p.id},
                        {"name", p.name},
                        {"rating", p.rating},
                        {"url", "https://codeforces.com/problemset/problem/" + contestId + "/" + index}
                    });
                }
                out["recommendations"][t.tagName] = list;
            }
            auto t2 = chrono::steady_clock::now();

            out["timing"] = {
                {"fetchMs", round1(chrono::duration<double, milli>(t1 - t0).count())},
                {"computeMs", round3(chrono::duration<double, milli>(t2 - t1).count())}
            };
            sendJson(res, 200, out);
        } catch (const exception& e) {
            cerr << "[Loi xu ly request] " << e.what() << endl;
            sendError(res, 500, "Lỗi máy chủ khi xử lý yêu cầu.");
        } catch (...) {
            sendError(res, 500, "Lỗi máy chủ không xác định.");
        }
    });

    const char* host = publicBind ? "0.0.0.0" : "127.0.0.1";
    cout << "\n>>> WEB SERVER DANG CHAY TAI: http://127.0.0.1:8080 (bind " << host << ") <<<\n";
    if (!svr.listen(host, 8080)) {
        cerr << "Khong mo duoc cong 8080 (co the dang bi chuong trinh khac dung)." << endl;
        curl_global_cleanup();
        return 1;
    }
    curl_global_cleanup();
    return 0;
}