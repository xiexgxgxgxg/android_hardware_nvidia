// MIUI beauty filters require text relocations and an obsolete C++ runtime.
// Neither feature is used by the Android camera API. Leave frames unchanged,
// report no face matches and keep the native Tegra image pipeline intact.
int RecoFaceInit() { return 0; }
void RecoFaceClear() {}
int RecoFaceAnalyze(unsigned char*, unsigned char*, int, int, int, int, int, int, float) {
    return 0;
}
void RecoFaceFinalize() {}

class SkinBeautifier {
public:
    explicit SkinBeautifier(bool);
    void setCamParam(int, int, bool, bool);
    void setRectArray(int*);
    void setParamArray(int*);
    void enable(bool);
    int process(unsigned char*, int, int, int, unsigned char*, unsigned char*, int, int, bool);
    void setParam(int, int, int, int);
};
SkinBeautifier::SkinBeautifier(bool) {}
void SkinBeautifier::setCamParam(int, int, bool, bool) {}
void SkinBeautifier::setRectArray(int*) {}
void SkinBeautifier::setParamArray(int*) {}
void SkinBeautifier::enable(bool) {}
int SkinBeautifier::process(unsigned char*, int, int, int, unsigned char*, unsigned char*,
                            int, int, bool) { return 0; }
void SkinBeautifier::setParam(int, int, int, int) {}

namespace android {
class Watermark {
public:
    Watermark();
    void watermark_execute(unsigned char*, unsigned char*, unsigned char*, int, int, int, int);
};
Watermark::Watermark() {}
void Watermark::watermark_execute(unsigned char*, unsigned char*, unsigned char*, int, int, int, int) {}
}
