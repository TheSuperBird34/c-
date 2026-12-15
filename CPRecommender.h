#ifndef CPRECOMMENDER_H
#define CPRECOMMENDER_H

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct problem {
    std::string id;
    std::string name;
    int rating = 0;
    std::vector<std::string> tags;
};

// Thong ke + cac thanh phan cua diem yeu (de giai trinh duoc tung con so)
struct TagStat {
    std::string tagName;
    int solvedCount = 0;        // so bai (co rating) da giai thuoc chu de
    int totalInPool = 0;        // so bai (co rating) cua chu de trong kho
    long long totalRating = 0;  // tong rating cac bai da giai (cung tap voi solvedCount)
    int wrongAttempts = 0;      // so lan nop loi (da gioi han moi bai)
    double coverage = 0.0;      // solved / totalInPool
    double avgRating = 0.0;     // totalRating / solvedCount
    double gap = 0.0;           // [0,1] thieu hut so voi chu de giai tot nhat
    double failRate = 0.0;      // [0,1] ty le loi da lam muot
    double level = 0.0;         // [0,1] avgRating thap hon trinh do R bao nhieu
    double weaknessScore = 0.0; // [0,100]
};

// Du lieu THEO PHIEN: moi request tao mot UserProfile rieng => khong dung do giua cac request
struct UserProfile {
    std::string handle;
    std::unordered_set<std::string> solvedProblems;  // id da AC (ke ca bai khong co rating)
    std::unordered_set<std::string> solvedNames;     // ten bai da AC (de loai bai trung Div1/Div2)
    std::unordered_map<std::string, int> tagCount;
    std::unordered_map<std::string, long long> tagRatingSum;
    std::unordered_map<std::string, int> tagWrong;

    int solvedCount() const { return static_cast<int>(solvedProblems.size()); }
};

enum class AnalyzeStatus { Ok, NotFound, RateLimited, NetworkError, ApiError };

struct AnalyzeResult {
    AnalyzeStatus status = AnalyzeStatus::Ok;
    std::string message;
};

// Sau khi loadProblemPool() xong, doi tuong nay CHI DOC => nhieu luong dung chung an toan.
class CPRecommender {
private:
    std::vector<problem> problemPool;
    std::unordered_map<std::string, size_t> idIndex;     // id -> vi tri trong problemPool
    std::unordered_map<std::string, int> totalTagPool;   // tag -> so bai co rating

public:
    static constexpr double kWeightGap = 0.4;
    static constexpr double kWeightFail = 0.3;
    static constexpr double kWeightLevel = 0.3;
    static constexpr int kZoneWidth = 400;               // vung phat trien gan [R, R+400]
    static constexpr int kMaxWrongPerProblem = 5;        // chan outlier: 1 bai nop 30 lan

    // Doc cache problems_cache.json neu con moi (< 24h), nguoc lai tai tu Codeforces.
    bool loadProblemPool();
    size_t poolSize() const { return problemPool.size(); }

    AnalyzeResult analyzeUser(const std::string& handle, UserProfile& profile) const;
    int fetchUserRating(const std::string& handle) const;  // 0 neu khong lay duoc / chua co rating

    std::vector<TagStat> getWeakestTags(const UserProfile& profile, int userRating, int topK = 5) const;
    std::vector<problem> recommendProblems(const UserProfile& profile, int userRating,
                                           const std::string& targetTag, int limit = 6) const;
};

#endif
