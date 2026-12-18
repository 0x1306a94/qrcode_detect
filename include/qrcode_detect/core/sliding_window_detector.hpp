//
//  sliding_window_detector.hpp
//  qrcode_detect
//
//  Created by king on 2026/3/23.
//

#ifndef __qrcode_detect_sliding_window_detector_hpp
#define __qrcode_detect_sliding_window_detector_hpp

#include <qrcode_detect/core/detector.hpp>

namespace qrcode {
namespace detect {
struct Rect;

class SlidingWindowDetector : public Detector {
  public:
    explicit SlidingWindowDetector(std::shared_ptr<Detector> detector,
                                   int maxWindowSize = 1280,
                                   float overlapRatio = 0.2f,
                                   bool stopOnFirst = false);
    ~SlidingWindowDetector() override;

    /// Calculate sliding window positions (static method for external use)
    static std::vector<Rect> CalculateWindows(int imageWidth, int imageHeight, int maxWindowSize = 1280, float overlapRatio = 0.2f);

    /// Calculate sliding window positions for an image (returns empty if image fits in maxWindowSize)
    static std::vector<Rect> CalculateWindows(const std::shared_ptr<cv::Mat> &image, int maxWindowSize = 1280, float overlapRatio = 0.2f);

    /// Detect QR codes in a single window and map coordinates back to the original image
    static std::optional<Result> DetectWindow(Detector &detector, const std::shared_ptr<cv::Mat> &image, const Rect &window, const std::string &traceId = "");

    /// Merge detection results from all windows, removing duplicates
    static Result MergeResults(std::vector<Result> &&results);

  protected:
    std::optional<Result> detectImpl(const cv::Mat &image, const std::string &traceId) override;

  private:
    /// Detect QR codes in a single window on a cv::Mat and map coordinates back to the original image
    static std::optional<Result> DetectWindowMat(Detector &detector, const cv::Mat &image, const Rect &window, const std::string &traceId);

    /// Map window coordinates to original image coordinates
    static Rect MapToOriginal(const Rect &rect, const Rect &window);

    /// Check if two rects represent the same QR code (based on content and position)
    static bool IsDuplicate(const Value &a, const Value &b);

    std::shared_ptr<Detector> detector_;
    int maxWindowSize_;
    float overlapRatio_;
    bool stopOnFirst_;
};

}  // namespace detect
}  // namespace qrcode

#endif /* __qrcode_detect_sliding_window_detector_hpp */
