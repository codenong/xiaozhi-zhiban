#include "audio_recorder.h"
#include "plog.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>

#include "opus.h"
#include "audioproc.h"

/* ---- 上行链诊断 dump (Q5/Q7 联调专用, 定位后移除):
 * 触摸 /var/upgrade/.rec_dump 存在即启用; 会话(sending)期间把
 * [ch0 ch1 ref post-NLMS] 四路 int16 交错写入 /tmp/rec_dump.raw,
 * 4MB 自动停. post 为最终送入 Opus 的数据, ch0/ch1/ref 为原始三路. */
#define REC_DUMP_FLAG   "/var/upgrade/.rec_dump"
#define REC_DUMP_PATH   "/tmp/rec_dump.raw"
#define REC_DUMP_MAX    (4 * 1024 * 1024)
static FILE   *s_dump_fp;
static long    s_dump_bytes;
static int16_t s_dump_buf[4096];
static int     s_dump_n;

static void rec_dump_close(void)
{
    if (s_dump_fp)
    {
        if (s_dump_n > 0)
            fwrite(s_dump_buf, sizeof(int16_t), (size_t)s_dump_n, s_dump_fp);
        fclose(s_dump_fp);
        s_dump_fp = NULL;
        PLOG_I("REC", "dump 关闭: 共 %ld 字节", s_dump_bytes);
    }
}

static void rec_dump_sample(int16_t ch0, int16_t ch1, int16_t ref, int16_t post)
{
    if (s_dump_n + 4 > (int)(sizeof(s_dump_buf) / sizeof(s_dump_buf[0])))
    {
        fwrite(s_dump_buf, sizeof(int16_t), (size_t)s_dump_n, s_dump_fp);
        s_dump_n = 0;
    }
    s_dump_buf[s_dump_n++] = ch0;
    s_dump_buf[s_dump_n++] = ch1;
    s_dump_buf[s_dump_n++] = ref;
    s_dump_buf[s_dump_n++] = post;
    s_dump_bytes += 8;
}

static void do_encode_send(audio_recorder_module_t *rec)
{
    int gate = rec->noise_gate_thresh;
    if (gate > 0 && rec->frame_count > 0)
    {
        long long sum = 0;
        for (int i = 0; i < rec->frame_count; i++)
        {
            int v = rec->mic_sample_buf[i];
            sum += (v < 0) ? -v : v;
        }
        int avg = (int)(sum / rec->frame_count);
        if (avg >= gate)
        {
            if (rec->gate_hold_frames == 0)
            {
                PLOG_D("REC", "近场门控开启: avg=%d >= gate=%d", avg, gate);
            }
            rec->gate_hold_frames = 8; /* 8 * 60ms = 480ms 防词尾截断 */
        }
        else if (rec->gate_hold_frames > 0)
        {
            rec->gate_hold_frames--;
        }
        else
        {
            memset(rec->mic_sample_buf, 0, (size_t)rec->frame_count * sizeof(int16_t));
        }
    }

    /* 环境底噪自适应 AGC (Q8定点: 256=1.0x, 640=2.5x) + 峰值防削波 */
    static int s_noise_floor = 40;
    static int s_gain_q8 = 640;
    static int s_max_gain_q8 = 896; /* 默认 3.50x，可由 /var/upgrade/.agc_max_gain 热覆盖 */
    static int s_agc_cfg_tick = 0;
    if ((s_agc_cfg_tick++ % 100) == 0)
    {
        int mq8 = 896;
        FILE *afp = fopen("/var/upgrade/.agc_max_gain", "r");
        if (afp)
        {
            double g = 0.0;
            if (fscanf(afp, "%lf", &g) == 1 && g >= 1.0 && g <= 6.0)
                mq8 = (int)(g * 256.0 + 0.5);
            fclose(afp);
        }
        s_max_gain_q8 = mq8;
    }
    int apply_q8 = 256;
    if (rec->frame_count > 0)
    {
        long long agc_sum = 0;
        int max_abs = 0;
        for (int i = 0; i < rec->frame_count; i++)
        {
            int v = rec->mic_sample_buf[i];
            int av = (v < 0) ? -v : v;
            agc_sum += av;
            if (av > max_abs) max_abs = av;
        }
        int frame_avg = (int)(agc_sum / rec->frame_count);

        if (gate == 0 && rec->sending)
        {
            if (frame_avg < s_noise_floor)
                s_noise_floor = (s_noise_floor * 7 + frame_avg) / 8;
            else if (frame_avg < (s_noise_floor * 5) / 2)
                s_noise_floor = (s_noise_floor * 31 + frame_avg) / 32;
            if (s_noise_floor < 15) s_noise_floor = 15;
            if (s_noise_floor > 500) s_noise_floor = 500;

            int target_q8;
            if (s_noise_floor <= 25)
                target_q8 = s_max_gain_q8;
            else if (s_noise_floor >= 140)
                target_q8 = 256;
            else
                target_q8 = s_max_gain_q8 - (s_noise_floor - 25) * (s_max_gain_q8 - 256) / (140 - 25);

            s_gain_q8 = (s_gain_q8 * 7 + target_q8) / 8;
            apply_q8 = s_gain_q8;
        }

        if (apply_q8 > 256 && max_abs > 0)
        {
            int max_q8 = (30000 * 256) / max_abs;
            if (max_q8 < 256) max_q8 = 256;
            if (apply_q8 > max_q8) apply_q8 = max_q8;
        }

        if (apply_q8 != 256)
        {
            for (int i = 0; i < rec->frame_count; i++)
            {
                int32_t s = ((int32_t)rec->mic_sample_buf[i] * apply_q8) >> 8;
                if (s > 32767) s = 32767;
                else if (s < -32768) s = -32768;
                rec->mic_sample_buf[i] = (int16_t)s;
            }
        }
    }

    int opus_len = opus_encode((OpusEncoder *)rec->opus_encoder,
                               rec->mic_sample_buf,
                               rec->frame_count,
                               rec->opus_output_buf,
                               RECORDER_OPUS_BUF_SIZE);

    rec->frame_count = 0;

    if (opus_len > 0)
    {
        if (rec->sending)
        {
            static int s_st_frames = 0, s_st_ok = 0, s_st_err = 0;
            static long long s_st_abs = 0;
            for (int k = 0; k < RECORDER_FRAME_SIZE; k++)
            {
                int v = rec->mic_sample_buf[k];
                s_st_abs += (v < 0) ? -v : v;
            }
            int sret = protocol_handler_send_audio(rec->proto, rec->opus_output_buf, opus_len);
            if (sret == 0) s_st_ok++;
            else s_st_err++;
            if (++s_st_frames >= 100)
            {
                int qlen = rec->proto ? rec->proto->send_queue_count : -1;
                PLOG_I("REC-STAT", "100帧(6s): avg_in=%lld nf=%d gain=%d.%02dx send_ok=%d send_err=%d q_len=%d",
                       s_st_abs / (100LL * RECORDER_FRAME_SIZE), s_noise_floor,
                       s_gain_q8 / 256, (s_gain_q8 % 256) * 100 / 256,
                       s_st_ok, s_st_err, qlen);
                s_st_frames = 0;
                s_st_ok = 0;
                s_st_err = 0;
                s_st_abs = 0;
            }
        }
        else if (audio_precache_is_active(&rec->precache))
        {
            audio_precache_push(&rec->precache, rec->opus_output_buf, opus_len);
        }
    }
    else if (opus_len < 0)
    {
        PLOG_W("REC", "opus_encode 编码失败: %d", opus_len);
    }
}

static void on_audio_data(const int16_t *data, int len, void *user_data)
{
    audio_recorder_module_t *rec = (audio_recorder_module_t *)user_data;
    if (!rec)
        return;

    if (rec->use_ffvp) return;
    if (!rec->sending && !audio_precache_is_active(&rec->precache))
        return; /* (Q7 诊断统计已移除, 2026-08-31: 每5s一条常驻日志写NAND, 发烫贡献源) */

    pthread_mutex_lock(&rec->mutex);

    /* dump 开关检测 (每批一次, 不逐样本) */
    if (rec->sending)
    {
        if (!s_dump_fp && access(REC_DUMP_FLAG, F_OK) == 0)
        {
            s_dump_fp = fopen(REC_DUMP_PATH, "wb");
            s_dump_bytes = 0;
            s_dump_n = 0;
            if (s_dump_fp)
                PLOG_I("REC", "dump 开启 -> %s (4MB 上限)", REC_DUMP_PATH);
        }
        else if (s_dump_fp && s_dump_bytes > REC_DUMP_MAX)
        {
            rec_dump_close();
            PLOG_I("REC", "dump 达 4MB 上限自动关闭");
        }
    }
    else if (s_dump_fp)
    {
        rec_dump_close();   /* 会话结束(停止发送)即收尾 */
    }

    int total_samples = len / 3;

    for (int i = 0; i < total_samples; i++)
    {
        /* 本地 AEC 兜底(Q2/Q3, 《08 方案》R-06):
         * mix = (mic0>>1)+(mic1>>1) 双麦等权混入, ref = ch2(V2 定论),
         * 输出干净 mono 供 Opus 上行. 原 data[i*3+1] 单通道直取路线废弃. */
        int16_t mic_mix = (int16_t)(((int32_t)data[i * 3 + 0] + data[i * 3 + 1]) >> 1);
        int16_t ref     = data[i * 3 + 2];
        /* cloud AEC 模式: 本地 NLMS 旁路(官方语义: 云端/本地互斥), 直通上行,
         * 由服务器按 timestamp 配对做源信号对消 */
        int16_t out = (rec->proto && rec->proto->cloud_aec)
                          ? mic_mix
                          : audioproc_process_sample(mic_mix, ref);
        rec->mic_sample_buf[rec->frame_count] = out;
        if (s_dump_fp)
            rec_dump_sample(data[i * 3 + 0], data[i * 3 + 1], ref,
                            rec->mic_sample_buf[rec->frame_count]);
        rec->frame_count++;

        if (rec->frame_count >= RECORDER_FRAME_SIZE)
        {
            do_encode_send(rec);
        }
    }

    pthread_mutex_unlock(&rec->mutex);
}

static int create_opus_encoder(audio_recorder_module_t *rec)
{
    int error;
    if (rec->opus_encoder)
    {
        opus_encoder_destroy((OpusEncoder *)rec->opus_encoder);
        rec->opus_encoder = NULL;
    }
    rec->opus_encoder = opus_encoder_create(RECORDER_SAMPLE_RATE, RECORDER_CHANNELS,
                                            OPUS_APPLICATION_VOIP, &error);
    if (!rec->opus_encoder || error != OPUS_OK)
    {
        PLOG_E("REC", "opus_encoder_create 创建失败: %d (%s)", error, opus_strerror(error));
        return -1;
    }
    opus_encoder_ctl((OpusEncoder *)rec->opus_encoder, OPUS_SET_BITRATE(RECORDER_BITRATE));
    opus_encoder_ctl((OpusEncoder *)rec->opus_encoder, OPUS_SET_COMPLEXITY(0));
    opus_encoder_ctl((OpusEncoder *)rec->opus_encoder, OPUS_SET_VBR(1));
    opus_encoder_ctl((OpusEncoder *)rec->opus_encoder, OPUS_SET_DTX(1));
    opus_encoder_ctl((OpusEncoder *)rec->opus_encoder, OPUS_SET_INBAND_FEC(0));
    return 0;
}

static int recorder_init_common(audio_recorder_module_t *rec, protocol_handler_t *proto, audio_dispatcher_t *disp)
{
    memset(rec, 0, sizeof(audio_recorder_module_t));
    rec->proto = proto;
    rec->disp = disp;

    if (create_opus_encoder(rec) != 0)
        return -1;

    audioproc_init(16000);   /* 本地AEC(NLMS兜底层)状态就绪 */

    pthread_mutex_init(&rec->mutex, NULL);
    audio_precache_init(&rec->precache);

    audio_dispatcher_register(disp, on_audio_data, rec);

    PLOG_I("REC", "初始化完成: 采样率=%d 声道=%d 码率=%d%s",
           RECORDER_SAMPLE_RATE, RECORDER_CHANNELS, RECORDER_BITRATE,
           proto ? "" : " (无proto)");
    return 0;
}

int audio_recorder_module_init(audio_recorder_module_t *rec, protocol_handler_t *proto, audio_dispatcher_t *disp)
{
    if (!rec || !proto || !disp)
        return -1;
    return recorder_init_common(rec, proto, disp);
}

int audio_recorder_module_early_init(audio_recorder_module_t *rec, audio_dispatcher_t *disp)
{
    if (!rec || !disp)
        return -1;
    return recorder_init_common(rec, NULL, disp);
}

void audio_recorder_module_set_proto(audio_recorder_module_t *rec, protocol_handler_t *proto)
{
    if (!rec || !proto)
        return;
    rec->proto = proto;
    PLOG_I("REC", "proto 已关联");
}

void audio_recorder_module_destroy(audio_recorder_module_t *rec)
{
    if (!rec)
        return;

    audio_recorder_module_stop_sending(rec);

    audio_precache_stop(&rec->precache);

    audio_dispatcher_unregister(rec->disp, on_audio_data);

    if (rec->opus_encoder)
    {
        opus_encoder_destroy((OpusEncoder *)rec->opus_encoder);
        rec->opus_encoder = NULL;
    }

    audio_precache_destroy(&rec->precache);
    pthread_mutex_destroy(&rec->mutex);
}

int audio_recorder_module_start_sending(audio_recorder_module_t *rec)
{
    if (!rec)
        return -1;

    pthread_mutex_lock(&rec->mutex);
    rec->frame_count = 0;
    rec->sending = true;
    pthread_mutex_unlock(&rec->mutex);

    PLOG_I("REC", "已开始发送录音");
    return 0;
}

int audio_recorder_module_stop_sending(audio_recorder_module_t *rec)
{
    if (!rec)
        return -1;

    pthread_mutex_lock(&rec->mutex);
    rec->sending = false;
    rec->frame_count = 0;
    pthread_mutex_unlock(&rec->mutex);

    PLOG_I("REC", "已停止发送录音");
    return 0;
}

bool audio_recorder_module_is_sending(audio_recorder_module_t *rec)
{
    if (!rec)
        return false;
    return rec->sending;
}

void audio_recorder_module_feed_ffvp(audio_recorder_module_t *rec, const int16_t *pcm, int samples)
{
    if (!rec || !pcm || samples <= 0)
        return;
    if (!rec->sending && !audio_precache_is_active(&rec->precache))
        return;

    pthread_mutex_lock(&rec->mutex);
    for (int i = 0; i < samples; i++)
    {
        rec->mic_sample_buf[rec->frame_count++] = pcm[i];
        if (rec->frame_count >= RECORDER_FRAME_SIZE)
        {
            do_encode_send(rec);
        }
    }
    pthread_mutex_unlock(&rec->mutex);
}
