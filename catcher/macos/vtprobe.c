/* 检查 FFmpeg 的 libavutil 是否注册了 videotoolbox hwdevice。 */
#include <libavutil/hwcontext.h>
#include <stdio.h>

int main(void)
{
    const char* name = av_hwdevice_get_type_name(AV_HWDEVICE_TYPE_VIDEOTOOLBOX);
    enum AVHWDeviceType t = av_hwdevice_find_type_by_name("videotoolbox");
    printf("av_hwdevice_get_type_name(VIDEOTOOLBOX)=%s find_type=%d\n",
           name ? name : "(null)", (int)t);
    if (t == AV_HWDEVICE_TYPE_NONE) {
        fprintf(stderr, "FAIL: FFmpeg 未注册 videotoolbox hwdevice\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
