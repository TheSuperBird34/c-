#include "CPRecommender.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <curl/curl.h>
#include <nlohmann/json.hpp>

using namespace std;
using json = nlohmann::json;

namespace {

const char* kCacheFile = "problems_cache.json";
const long long kCacheTtlSeconds = 24LL * 3600;  // 24 gio
const char* kCaBundle = "cacert.pem";            // dat canh web_app.exe de bat xac thuc SSL

const vector<string>& coreTags() {
    static const vector<string> tags = {
        "dp", "greedy", "math", "implementation", "data structures",
        "graphs", "binary search", "trees", "strings", "number theory",
        "combinatorics", "two pointers", "dfs and similar", "bitmasks"
    };
    return tags;
}

AnalyzeResult makeResult(AnalyzeStatus st, const string& msg) {
    AnalyzeResult r;
    r.status = st;
    r.message = msg;
    return r;
}

// Doc map ma KHONG chen phan tu moi (khac operator[]) => dung duoc trong ham const
template <class M>
typename M::mapped_type getOr(const M& m, const string& key) {
    auto it = m.find(key);
    return it == m.end() ? typename M::mapped_type{} : it->second;
}

size_t WriteCallback(void* contents, size_t size, size_t nmemb, string* output) {
    size_t totalSize = size * nmemb;
    output->append(static_cast<char*>(contents), totalSize);
    return totalSize;
}

struct HttpResult {
    bool ok = false;
    string body;
    string error;
};

HttpResult fetchURL(const string& url) {
    HttpResult r;
    CURL* curl = curl_easy_init();
    if (!curl) {
        r.error = "Khong khoi tao duoc libcurl";
        return r;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r.body);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CPRecommender/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    // Uu tien xac thuc chung chi neu co cacert.pem; neu khong thi moi tat (va canh bao 1 lan)
    ifstream ca(kCaBundle);
    if (ca.good()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, kCaBundle);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    } else {
        static once_flag warned;
        call_once(warned, [] {
            cerr << "[Canh bao] Khong thay cacert.pem -> dang TAT xac thuc SSL. "
                    "Dat cacert.pem canh file .exe de bat lai." << endl;
        });
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    }

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        r.ok = true;
    } else {
        r.error = curl_easy_strerror(res);
        cerr << "[Loi mang] " << r.error << endl;
    }
    curl_easy_cleanup(curl);
    return r;
}

string urlEscape(const string& s) {
    CURL* curl = curl_easy_init();
    char* e = curl ? curl_easy_escape(curl, s.c_str(), static_cast<int>(s.size())) : nullptr;
    string out = e ? e : "";
    if (e) curl_free(e);
    if (curl) curl_easy_cleanup(curl);
    return out;
}

// Goi API Codeforces; tu thu lai 1 lan neu bi gioi han tan suat; phan loai loi ro rang
bool callCodeforces(const string& url, json& out, AnalyzeResult& err) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        HttpResult http = fetchURL(url);
        if (!http.ok || http.body.empty()) {
            err = makeResult(AnalyzeStatus::NetworkError,
                             "Không kết nối được tới Codeforces (" + http.error + ").");
            return false;
        }
        string status, comment;
        try {
            out = json::parse(http.body);
            status = out.value("status", "");
            comment = out.value("comment", "");
        } catch (const exception&) {
            err = makeResult(AnalyzeStatus::ApiError, "Codeforces trả về dữ liệu không hợp lệ.");
            return false;
        }
        if (status == "OK") return true;

        if (comment.find("limit exceeded") != string::npos) {
            if (attempt == 0) {
                this_thread::sleep_for(chrono::seconds(2));
                continue;
            }
            err = makeResult(AnalyzeStatus::RateLimited, "Codeforces đang giới hạn tần suất, hãy thử lại sau ít giây.");
            return false;
        }
        if (comment.find("not found") != string::npos || comment.find("handle") != string::npos) {
            err = makeResult(AnalyzeStatus::NotFound, "Không tìm thấy tài khoản Codeforces này.");
            return false;
        }
        err = makeResult(AnalyzeStatus::ApiError, "Codeforces báo lỗi: " + comment);
        return false;
    }
    return false;
}

// Chi tinh cac verdict that su la "lam sai", bo COMPILATION_ERROR, SKIPPED, TESTING, CHALLENGED...
bool isRealFailure(const string& verdict) {
    static const unordered_set<string> kFail = {
        "WRONG_ANSWER", "RUNTIME_ERROR", "TIME_LIMIT_EXCEEDED",
        "MEMORY_LIMIT_EXCEEDED", "IDLENESS_LIMIT_EXCEEDED"
    };
    return kFail.count(verdict) > 0;
}

bool parsePool(const json& data, vector<problem>& pool,
               unordered_map<string, size_t>& idIndex, unordered_map<string, int>& tagPool) {
    try {
        if (data.value("status", "") != "OK") return false;
        pool.clear();
        idIndex.clear();
        tagPool.clear();

        for (const auto& item : data.at("result").at("problems")) {
            if (!item.contains("contestId") || !item.contains("index") || !item.contains("rating")) continue;

            problem p;
            p.id = to_string(item["contestId"].get<int>()) + item["index"].get<string>();
            p.name = item.value("name", string());
            p.rating = item["rating"].get<int>();
            if (item.contains("tags")) {
                for (const auto& tag : item["tags"]) p.tags.push_back(tag.get<string>());
            }
            for (const auto& t : p.tags) tagPool[t]++;
            idIndex[p.id] = pool.size();
            pool.push_back(std::move(p));
        }
        return !pool.empty();
    } catch (const exception& e) {
        cerr << "[Loi phan tich JSON] " << e.what() << endl;
        return false;
    }
}

bool readCache(json& data, long long& fetchedAt) {
    ifstream f(kCacheFile);
    if (!f) return false;
    try {
        json wrapper = json::parse(f);
        fetchedAt = wrapper.at("fetchedAt").get<long long>();
        data = wrapper.at("data");
        return true;
    } catch (...) {
        return false;
    }
}

void writeCache(const string& rawBody) {
    ofstream f(kCacheFile, ios::binary);
    if (!f) return;
    f << "{\"fetchedAt\":" << static_cast<long long>(time(nullptr)) << ",\"data\":" << rawBody << "}";
}

}  // namespace

// ---------------------------------------------------------------------------
// Kho bai (nap 1 lan luc khoi dong, sau do chi doc)
// ---------------------------------------------------------------------------
bool CPRecommender::loadProblemPool() {
    long long now = static_cast<long long>(time(nullptr));
    json cached;
    long long fetchedAt = 0;
    bool haveCache = readCache(cached, fetchedAt);

    if (haveCache && now - fetchedAt < kCacheTtlSeconds &&
        parsePool(cached, problemPool, idIndex, totalTagPool)) {
        cout << "Nap " << problemPool.size() << " bai tu cache (con moi)." << endl;
        return true;
    }

    cout << "Dang tai danh sach bai tap tu Codeforces..." << endl;
    HttpResult http = fetchURL("https://codeforces.com/api/problemset.problems");
    if (http.ok && !http.body.empty()) {
        try {
            json data = json::parse(http.body);
            if (parsePool(data, problemPool, idIndex, totalTagPool)) {
                writeCache(http.body);
                cout << "Da tai xong " << problemPool.size() << " bai tap." << endl;
                return true;
            }
        } catch (const exception& e) {
            cerr << "[Loi phan tich JSON] " << e.what() << endl;
        }
    }

    if (haveCache && parsePool(cached, problemPool, idIndex, totalTagPool)) {
        cerr << "[Canh bao] Khong tai duoc du lieu moi, dung cache cu (" << problemPool.size() << " bai)." << endl;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Phan tich 1 nguoi dung -> ghi vao UserProfile cua rieng request do
// ---------------------------------------------------------------------------
AnalyzeResult CPRecommender::analyzeUser(const string& handle, UserProfile& profile) const {
    profile = UserProfile();
    profile.handle = handle;

    json data;
    AnalyzeResult err;
    if (!callCodeforces("https://codeforces.com/api/user.status?handle=" + urlEscape(handle), data, err)) {
        return err;
    }

    try {
        unordered_map<string, int> wrongPerProblem;

        for (const auto& sub : data.at("result")) {
            if (!sub.contains("verdict") || !sub.contains("problem")) continue;
            const auto& pr = sub["problem"];
            if (!pr.contains("contestId") || !pr.contains("index")) continue;

            string id = to_string(pr["contestId"].get<int>()) + pr["index"].get<string>();
            string verdict = sub["verdict"].get<string>();
            auto it = idIndex.find(id);

            if (verdict == "OK") {
                if (!profile.solvedProblems.insert(id).second) continue;  // loai nop trung
                if (pr.contains("name")) profile.solvedNames.insert(pr["name"].get<string>());
                // Chi tinh thong ke chu de voi bai CO TRONG KHO (co rating) => tu so/mau so cung tap
                if (it != idIndex.end()) {
                    const problem& p = problemPool[it->second];
                    for (const auto& tag : p.tags) {
                        profile.tagCount[tag]++;
                        profile.tagRatingSum[tag] += p.rating;
                    }
                }
            } else if (isRealFailure(verdict) && it != idIndex.end()) {
                wrongPerProblem[id]++;
            }
        }

        // Moi bai chi dong gop toi da kMaxWrongPerProblem lan loi vao tung tag cua no
        for (const auto& kv : wrongPerProblem) {
            const problem& p = problemPool[idIndex.at(kv.first)];
            int capped = min(kv.second, kMaxWrongPerProblem);
            for (const auto& tag : p.tags) profile.tagWrong[tag] += capped;
        }
    } catch (const exception& e) {
        return makeResult(AnalyzeStatus::ApiError, string("Không phân tích được dữ liệu nộp bài: ") + e.what());
    }
    return AnalyzeResult();
}

int CPRecommender::fetchUserRating(const string& handle) const {
    json data;
    AnalyzeResult err;
    if (!callCodeforces("https://codeforces.com/api/user.info?handles=" + urlEscape(handle), data, err)) {
        return 0;
    }
    try {
        const auto& u = data.at("result").at(0);
        if (u.contains("rating")) return u["rating"].get<int>();
    } catch (...) {
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Cong thuc diem yeu (moi thanh phan nam trong [0,1]):
//   gap   = 1 - coverage / max(coverage cac chu de)
//   fail  = (wrong + 1) / (wrong + solved + 2)            (lam muot Laplace)
//   level = clamp((R - avgRating) / 400, 0, 1);  =1 neu chua giai bai nao
//   score = 100 * (0.4*gap + 0.3*fail + 0.3*level)
// ---------------------------------------------------------------------------
vector<TagStat> CPRecommender::getWeakestTags(const UserProfile& profile, int userRating, int topK) const {
    vector<TagStat> stats;
    double maxCoverage = 0.0;

    for (const auto& tag : coreTags()) {
        TagStat s;
        s.tagName = tag;
        s.solvedCount = getOr(profile.tagCount, tag);
        s.totalInPool = max(1, getOr(totalTagPool, tag));
        s.totalRating = getOr(profile.tagRatingSum, tag);
        s.wrongAttempts = getOr(profile.tagWrong, tag);
        s.coverage = static_cast<double>(s.solvedCount) / s.totalInPool;
        s.avgRating = s.solvedCount > 0 ? static_cast<double>(s.totalRating) / s.solvedCount : 0.0;
        maxCoverage = max(maxCoverage, s.coverage);
        stats.push_back(s);
    }

    for (auto& s : stats) {
        s.gap = maxCoverage > 0.0 ? 1.0 - s.coverage / maxCoverage : 1.0;
        s.failRate = (s.wrongAttempts + 1.0) / (s.wrongAttempts + s.solvedCount + 2.0);
        s.level = s.solvedCount == 0 ? 1.0
                                     : clamp((userRating - s.avgRating) / kZoneWidth, 0.0, 1.0);
        s.weaknessScore = 100.0 * (kWeightGap * s.gap + kWeightFail * s.failRate + kWeightLevel * s.level);
    }

    // Tie-break theo ten tag => ket qua xac dinh, khong phu thuoc std::sort khong on dinh
    sort(stats.begin(), stats.end(), [](const TagStat& a, const TagStat& b) {
        if (a.weaknessScore != b.weaknessScore) return a.weaknessScore > b.weaknessScore;
        return a.tagName < b.tagName;
    });

    if (topK >= 0 && static_cast<int>(stats.size()) > topK) stats.resize(topK);
    return stats;
}

// ---------------------------------------------------------------------------
// De xuat: chua giai, rating trong [R, R+400], dung tag; lay mau deu qua ca vung
// (khong chi lay nhung bai de nhat), xuat ra theo rating tang dan.
// ---------------------------------------------------------------------------
vector<problem> CPRecommender::recommendProblems(const UserProfile& profile, int userRating,
                                                 const string& targetTag, int limit) const {
    vector<problem> candidates;
    if (limit <= 0) return candidates;

    for (const auto& p : problemPool) {
        if (profile.solvedProblems.count(p.id)) continue;
        if (profile.solvedNames.count(p.name)) continue;  // bai tuong duong Div1/Div2 da giai
        if (p.rating < userRating || p.rating > userRating + kZoneWidth) continue;
        if (find(p.tags.begin(), p.tags.end(), targetTag) != p.tags.end()) candidates.push_back(p);
    }

    sort(candidates.begin(), candidates.end(), [](const problem& a, const problem& b) {
        if (a.rating != b.rating) return a.rating < b.rating;
        return a.id < b.id;
    });

    size_t n = candidates.size();
    if (static_cast<int>(n) > limit) {
        vector<problem> picked;
        if (limit == 1) {
            picked.push_back(candidates[0]);
        } else {
            for (int i = 0; i < limit; ++i) {
                picked.push_back(candidates[static_cast<size_t>(i) * (n - 1) / (limit - 1)]);
            }
        }
        candidates.swap(picked);
    }
    return candidates;
}
