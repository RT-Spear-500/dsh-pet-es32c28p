/**
 * @file ui_bubble.c
 * @brief 顶部对话气泡：圆角半透明底板 + 小尾巴 + 头像点 + 打字机 + 长文本分页。
 *
 * 中文字体说明：台词完全由上层通过 ui_bubble_set_text() 传入 UTF-8。打字机、换行、
 * 分页都按 UTF-8 码点推进，不按字节切（把一个汉字劈成两个字节会渲染成两个方框）。
 *
 * 排版三档（气泡高度 UI_BUBBLE_H = 46 是 ui_layout.h 的编译期契约，本轮不动：
 * UI_STAGE_Y 依赖它，改高会把舞台/底栏整体推下去）：
 *   1) 短台词：body(16px) 单行，垂直居中 —— 与旧版视觉一致；
 *   2) 中等台词：body 一行放不下 → small(14px) 自动换行成两行（17px * 2 = 34 < 46）；
 *   3) 超长台词：small 两行仍放不下 → 分页：每页两行 + 自动翻页 + 底部细进度条。
 *
 * 【为什么分页而不是连续滚动】46px 的气泡里滚动可视区不到两行，边滚边读很累，
 * 而且滚动容易和圆角/阴影/裁剪打架；分页每页都是完整的两行，停留时间可控，
 * 实现上只是"文本切段 + 换一次标签内容"，不额外占 RAM，也不依赖滚动裁剪的细节。
 *
 * 【为什么不用 ui_fonts.tiny(10px) 硬塞】10px 中文在 320x240 上笔画会糊成一团，
 * 屏是桌宠的"脸"，可读性优先；宁可多翻一页。
 */

#include "ui/ui_bubble.h"

#include <string.h>

#include "hal/hal.h"
#include "ui/ui_layout.h"
#include "ui/ui_theme.h"

/**
 * 全文缓冲（UTF-8 字节）。bridge 侧 `say` 的上限是 160 码点：160 个汉字 = 480 字节，
 * 512 留出余量。旧值 192 只能放 64 个汉字，长台词会被硬截断 —— 这正是本轮要修的。
 */
#define TEXT_CAP 512
/** 截断时补 "…"，给它留 3 字节 + 结尾 '\0'。 */
#define TEXT_TAIL_RESERVE 4

#define TYPEWRITER_PERIOD_MS 28
/** 分页时整段要翻好几页，仍按 28ms/字打字要等十几秒；加快到 14ms。 */
#define TYPEWRITER_PERIOD_PAGED_MS 14

/**
 * 分页停留时长的**默认值**；真正的值可由 ui_bubble_set_page_timing() 配置。
 *
 * 【为什么可配】用户反馈 1.2 s 翻一页太快，长句还没读完就跳走了；而"多久算够"
 * 同时取决于这一页有多少字、以及用户自己的阅读节奏 —— 编译期常量满足不了。
 * 于是策略交给 bridge 在 welcome.ui 里下发：per_char_ms>0 时按"本页字数×每字毫秒"
 * 随页长缩放，fixed_ms 当固定值或上限；拿不到配置时用下面这组默认值。
 *
 * 【默认值怎么定的（M7.16 实测，不再拍脑袋）】用板上同一个 TTS 音色
 * （edge/zh-CN-XiaoyiNeural）合成 7 段中英文混排台词，ffmpeg 转 16k PCM 量时长：
 * 原始 4.10~5.43 字/秒（均值 4.41）；音频末尾固定带 ~0.86 s 静音，按有效语音
 * 算是 181~191 ms/字（长回复 121 字实测 21.96 s → 181 ms/字）。分页是按"整段
 * 回复连续说"来走的，尾部静音只出现一次、不该摊到每一页，所以取 **190 ms/字**
 * （≈5.3 字/秒）；固定上限提到 **12 s** —— 2 行×14px 一页最多 ~40 字，正好落在
 * 上限内（40 字 × 190 = 7.6 s）。
 */
#define PAGE_HOLD_DEFAULT_MS 12000
#define PAGE_HOLD_PER_CHAR_DEFAULT_MS 190
/** 兜底钳制区间：bridge 配错也不会把气泡卡死（太长）或闪成幻灯片（太短）。 */
#define PAGE_HOLD_MIN_MS 1500
#define PAGE_HOLD_MAX_MS 60000
#define PAGE_HOLD_PER_CHAR_MAX_MS 2000

/**
 * 气泡里最多排几行（两行 small 共 34px，46px 的气泡放得下）。
 * 注意别写成 LINE_MAX：那是 picolibc / system limits.h 里的系统宏（2048），
 * 固件开了 -Werror，重定义会直接把整条固件构建打红。
 */
#define BUBBLE_LINE_MAX 2

#define AVATAR_SIZE 16
#define AVATAR_X 12
#define TEXT_X 38
#define TEXT_W (UI_BUBBLE_W - TEXT_X - 14)

/* 分页进度条：细横线，只有分页时才显示。位置在两行文字下面、气泡下沿上面，避开圆角。
 * 为什么靠左而不是居中：气泡下沿正中是小尾巴，半透明气泡会把它透成一个亮菱形，
 * 横线穿过菱形很难看；左边这条轨道和文字左对齐，也顺便像"两句台词的下划线"。 */
#define PROGRESS_W 88
#define PROGRESS_H 2
#define PROGRESS_X TEXT_X
#define PROGRESS_Y (UI_BUBBLE_H - 5)

/** 一种字号的排版预算：字体 + 允许的文本总高（行数 × 行高）。 */
typedef struct {
    const lv_font_t *font;
    int32_t max_h;
} fit_budget_t;

static lv_obj_t *s_root;
static lv_obj_t *s_tail; /**< 小尾巴：和底板同生共隐，空内容时不留半截影子 */
static lv_obj_t *s_label;
static lv_obj_t *s_progress_track;
static lv_obj_t *s_progress_fill;
static lv_timer_t *s_typer;
static lv_timer_t *s_flip;

static char s_full[TEXT_CAP];
static size_t s_len;        /**< 全文字节数 */
static size_t s_page_start; /**< 当前页首字节在 s_full 里的偏移（码点边界） */
static size_t s_page_end;   /**< 当前页尾后一字节（码点边界） */
static size_t s_shown;      /**< 当前页已打出的字节数 */
static size_t s_cp_total;   /**< 全文码点数（进度条分母） */
static size_t s_cp_base;    /**< 当前页之前已展示的码点数 */
static size_t s_cp_shown;   /**< 当前页已打出的码点数 */
static size_t s_page_no;    /**< 当前是第几页（从 1 开始，收尾时打进日志） */
static fit_budget_t s_fit;  /**< 当前台词生效的排版预算 */
static bool s_paged;        /**< 当前台词是否分页 */
static bool s_done;         /**< 当前台词是否已全部展示完 */

/* 分页停留策略（ui_bubble_set_page_timing 写入，page_begin 读取）：
 * fixed 是"固定值 / 上限"，per_char 是"每字毫秒"（0 = 不按字数）。
 * 只在 page_begin() 里读，所以配置中途变化不影响当前页，只作用于下一页。 */
static uint32_t s_page_hold_ms = PAGE_HOLD_DEFAULT_MS;
static uint32_t s_page_per_char_ms = PAGE_HOLD_PER_CHAR_DEFAULT_MS;

/** 返回 UTF-8 码点占用的字节数（只看首字节，足够安全）。 */
static size_t utf8_seq_len(unsigned char lead)
{
    if (lead < 0x80u) {
        return 1;
    }
    if ((lead & 0xE0u) == 0xC0u) {
        return 2;
    }
    if ((lead & 0xF0u) == 0xE0u) {
        return 3;
    }
    if ((lead & 0xF8u) == 0xF0u) {
        return 4;
    }
    return 1; /* 非法首字节：按单字节推进，避免死循环 */
}

/** 数 [0, end) 里的码点数（end 必须是码点边界）。 */
static size_t count_codepoints(size_t end)
{
    size_t n = 0;
    for (size_t i = 0; i < end; i += utf8_seq_len((unsigned char)s_full[i])) {
        n++;
    }
    return n;
}

/**
 * 量 [start, end) 这段文字在 font 下按 TEXT_W 自动换行后的尺寸。
 *
 * 用临时 '\0' 让 LVGL 直接量子串，而不是另拷一份：s_full 本身就是全文，改两个字节
 * 再还原，比常驻第二份 TEXT_CAP 缓冲省 512 字节 RAM（真机 RAM 比 flash 金贵）。
 * end 必须落在码点边界上，否则会把汉字切一半。
 */
static void measure_span(size_t start, size_t end, const lv_font_t *font, lv_point_t *size)
{
    const char saved = s_full[end];
    s_full[end] = '\0';
    lv_text_get_size(size, &s_full[start], font, 0, 0, TEXT_W, LV_TEXT_FLAG_NONE);
    s_full[end] = saved;
}

/** ASCII 词字符：分页时只对英文/数字考虑"别把单词劈两半"，中文任意两字之间都能断。 */
static bool is_word_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/**
 * 切点正好落在 ASCII 单词中间时，退到该词开头。
 * 为什么要退：中文没有空格，怎么断都不难看；英文 "descri|ption" 跨页断词则很难读。
 * 整页就是一个超长单词（例如 URL）时没有词首可退，保留原切点，保证每页都有进展。
 */
static size_t back_to_word_start(size_t start, size_t end)
{
    if (end >= s_len || !is_word_char(s_full[end - 1]) || !is_word_char(s_full[end])) {
        return end; /* 已在全文末尾，或切点本来就在词/字边界上 */
    }
    size_t p = end;
    while (p > start && is_word_char(s_full[p - 1])) {
        p--;
    }
    return (p > start) ? p : end;
}

/**
 * 从 start 起找当前页能容纳的最远码点边界：高度不超预算、宽度不超 TEXT_W。
 * 逐码点试量即可 —— 一页最多百来个字，一次 set_text 只算几页，耗时在微秒级。
 */
static size_t fit_page_end(size_t start)
{
    size_t end = start;
    while (end < s_len) {
        size_t next = end + utf8_seq_len((unsigned char)s_full[end]);
        if (next > s_len) {
            next = s_len;
        }
        lv_point_t size;
        measure_span(start, next, s_fit.font, &size);
        /* 高过预算 = 这一页排不下；宽过 TEXT_W = 遇到放不下的长单词（LVGL 不会从
         * 单词中间断行，会横向撑出气泡）。两种情况都退到上一个码点收页。 */
        if (size.y > s_fit.max_h || size.x > TEXT_W) {
            break;
        }
        end = next;
    }

    if (end == start) {
        /* 一个字都放不下（正常不会发生，单字宽都远小于 TEXT_W）：至少推进一步，
         * 否则翻页会原地打转。 */
        end = start + utf8_seq_len((unsigned char)s_full[start]);
        if (end > s_len) {
            end = s_len;
        }
    } else {
        end = back_to_word_start(start, end);
    }
    return end;
}

/** 把标签按实际文字高度在气泡内垂直居中（单行页/两行页都居中，翻页时视觉不跳）。 */
static void layout_label(int32_t text_h, const lv_font_t *font)
{
    lv_obj_set_style_text_font(s_label, font, 0);
    lv_obj_set_pos(s_label, TEXT_X, (UI_BUBBLE_H - text_h) / 2);
    lv_obj_set_size(s_label, TEXT_W, text_h);
}

/**
 * 整框显隐（底板 + 小尾巴；头像/文字/进度条都是 s_root 的子对象，跟着走）。
 *
 * 【为什么要隐藏而不是只清文字】气泡底板是常驻对象，清空文字后仍会画出一块
 * 46px 高的空圆角条 + 小尾巴 —— 空闲时看就像屏幕上永远挂着一个"对话框占位"。
 * 没有台词时整框隐藏，来台词时再显示，视觉上和"宠物自己冒出一句话"一致。
 */
static void frame_show(bool on)
{
    if (s_root == NULL) {
        return;
    }
    if (on) {
        lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        if (s_tail != NULL) {
            lv_obj_remove_flag(s_tail, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        if (s_tail != NULL) {
            lv_obj_add_flag(s_tail, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void progress_show(bool on)
{
    if (on) {
        lv_obj_remove_flag(s_progress_track, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_progress_fill, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_progress_track, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_progress_fill, LV_OBJ_FLAG_HIDDEN);
    }
}

/** 进度条按"已展示码点 / 全文码点"填：打字时连续走，翻页时接着走。 */
static void progress_update(void)
{
    if (!s_paged || s_cp_total == 0) {
        return;
    }
    const int32_t done = (int32_t)(s_cp_base + s_cp_shown);
    int32_t w = (int32_t)PROGRESS_W * done / (int32_t)s_cp_total;
    if (w < 1) {
        w = 1; /* 留 1px：让用户第一眼就知道"这段还有下文" */
    }
    lv_obj_set_width(s_progress_fill, w);
}

/**
 * 把「当前页已打出的前缀」写进标签。
 * 页尾也要临时截断：否则 LVGL 会把下一页的字也排进来（两行标签只露前两行），
 * 打字过程就会看到"没打出来的字提前占了位置"。
 */
static void label_show_prefix(void)
{
    const size_t cut = s_page_start + s_shown;
    const char saved_cut = s_full[cut];
    const char saved_end = s_full[s_page_end];
    s_full[cut] = '\0';
    s_full[s_page_end] = '\0';
    lv_label_set_text(s_label, &s_full[s_page_start]);
    s_full[s_page_end] = saved_end;
    s_full[cut] = saved_cut;
    progress_update();
}

/**
 * 按当前策略算"这一页该停多久"（毫秒）。
 *
 * 规则（bridge 契约）：per_char_ms>0 → hold = clamp(本页码点数 × per_char_ms, 1500, fixed_ms)；
 * per_char_ms==0 → hold = clamp(fixed_ms, 1500, 60000)。下限 1.5 s 是"再快也得看清"
 * 的兜底，上限 60 s 防止配置把气泡卡成永久不动。
 */
static uint32_t page_hold_for(size_t page_cp)
{
    uint32_t hold;
    if (s_page_per_char_ms > 0) {
        /* 按字数放大后再用 fixed 封顶：长页多停、短页少停，但都不会超过上限。 */
        hold = (uint32_t)page_cp * s_page_per_char_ms;
        if (hold < PAGE_HOLD_MIN_MS) {
            hold = PAGE_HOLD_MIN_MS;
        }
        if (hold > s_page_hold_ms) {
            hold = s_page_hold_ms;
        }
    } else {
        hold = s_page_hold_ms;
    }
    if (hold < PAGE_HOLD_MIN_MS) {
        hold = PAGE_HOLD_MIN_MS;
    }
    if (hold > PAGE_HOLD_MAX_MS) {
        hold = PAGE_HOLD_MAX_MS;
    }
    return hold;
}

/** 从 start 开始一页：切页尾、按该页真实高度排版、清空打字进度。 */
static void page_begin(size_t start)
{
    s_page_start = start;
    s_page_end = fit_page_end(start);
    s_shown = 0;
    s_cp_shown = 0;
    s_page_no++;

    /* 本页码点数 × 每字毫秒 = 停留时长（分成两行的一页最多三十几个汉字，量一次在微秒级）。
     * flip 是**单次**定时器，每页都要重设 period；否则会沿用上一页（或初始默认）的时长。 */
    const size_t page_cp = count_codepoints(s_page_end) - count_codepoints(s_page_start);
    const uint32_t hold_ms = page_hold_for(page_cp);
    lv_timer_set_period(s_flip, hold_ms);

    lv_point_t size;
    measure_span(s_page_start, s_page_end, s_fit.font, &size);
    /* 按"整页"的高度排版而不是按"已打出的字"排版：两行页写到一半时不会上下跳。 */
    layout_label(size.y, s_fit.font);
    label_show_prefix();

    /* 分页边界留一行 INFO：上板时看串口就能确认"长台词到底翻没翻页"、某一页多了/少了字，
     * 以及**这一页实际会停多久**（核对 bridge 下发的分页策略有没有生效）。
     * 只在分页档才打（每页一行），普通两行档不刷。 */
    if (s_paged) {
        dsh_hal_log(DSH_HAL_LOG_INFO, "ui.bubble", "page %u bytes %u..%u of %u hold %ums",
                    (unsigned)s_page_no, (unsigned)s_page_start, (unsigned)s_page_end,
                    (unsigned)s_len, (unsigned)hold_ms);
    }
}

static void typer_cb(lv_timer_t *timer)
{
    (void)timer;
    const size_t page_len = s_page_end - s_page_start;
    if (s_shown < page_len) {
        s_shown += utf8_seq_len((unsigned char)s_full[s_page_start + s_shown]);
        if (s_shown > page_len) {
            s_shown = page_len;
        }
        s_cp_shown++;
        label_show_prefix();
    }

    if (s_shown < page_len) {
        return;
    }

    /* 这一页打完了：后面还有字就等一会儿自动翻页，没有就收工。 */
    lv_timer_pause(s_typer);
    if (s_page_end < s_len) {
        lv_timer_set_repeat_count(s_flip, 1);
        lv_timer_reset(s_flip);
        lv_timer_resume(s_flip);
    } else {
        s_done = true;
        /* 一句"翻完几页"的日志：上板后看长台词有没有被漏页，比截图直观。 */
        dsh_hal_log(DSH_HAL_LOG_INFO, "ui.bubble", "text done: %u page(s) shown", (unsigned)s_page_no);
    }
}

static void flip_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_page_end >= s_len) {
        s_done = true;
        return;
    }
    s_cp_base += s_cp_shown; /* 整页已展示，进度条基准前移 */
    page_begin(s_page_end);
    lv_timer_reset(s_typer);
    lv_timer_resume(s_typer);
}

static lv_obj_t *create_tail(lv_obj_t *parent)
{
    lv_obj_t *tail = lv_obj_create(parent);
    lv_obj_remove_style_all(tail);
    lv_obj_set_size(tail, UI_BUBBLE_TAIL, UI_BUBBLE_TAIL);
    lv_obj_set_pos(tail, UI_BUBBLE_X + (UI_BUBBLE_W - UI_BUBBLE_TAIL) / 2,
                   UI_BUBBLE_Y + UI_BUBBLE_H - UI_BUBBLE_TAIL / 2);
    lv_obj_set_style_bg_color(tail, lv_color_hex(UI_COLOR_BUBBLE), 0);
    lv_obj_set_style_bg_opa(tail, 236, 0);
    lv_obj_set_style_radius(tail, 3, 0);
    /* 方形旋转 45° 当小尾巴：上半被气泡盖住，下半露出一个尖。 */
    lv_obj_set_style_transform_rotation(tail, 450, 0);
    lv_obj_set_style_transform_pivot_x(tail, UI_BUBBLE_TAIL / 2, 0);
    lv_obj_set_style_transform_pivot_y(tail, UI_BUBBLE_TAIL / 2, 0);
    lv_obj_remove_flag(tail, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return tail;
}

static lv_obj_t *create_progress_bar(lv_obj_t *parent, uint32_t color, lv_opa_t opa, int32_t width)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, PROGRESS_X, PROGRESS_Y);
    lv_obj_set_size(bar, width, PROGRESS_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(bar, opa, 0);
    lv_obj_set_style_radius(bar, PROGRESS_H / 2, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
    return bar;
}

void ui_bubble_create(lv_obj_t *parent)
{
    if (s_root != NULL || parent == NULL) {
        return;
    }

    /* 先建尾巴、后建气泡：气泡在上层，尾巴上半被遮住 → 看起来是一个整体。 */
    s_tail = create_tail(parent);

    s_root = lv_obj_create(parent);
    lv_obj_remove_style_all(s_root);
    lv_obj_add_style(s_root, ui_style(UI_STYLE_BUBBLE), 0);
    lv_obj_set_pos(s_root, UI_BUBBLE_X, UI_BUBBLE_Y);
    lv_obj_set_size(s_root, UI_BUBBLE_W, UI_BUBBLE_H);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *avatar = lv_obj_create(s_root);
    lv_obj_remove_style_all(avatar);
    lv_obj_add_style(avatar, ui_style(UI_STYLE_AVATAR), 0);
    lv_obj_set_pos(avatar, AVATAR_X, (UI_BUBBLE_H - AVATAR_SIZE) / 2);
    lv_obj_set_size(avatar, AVATAR_SIZE, AVATAR_SIZE);
    lv_obj_remove_flag(avatar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_label = lv_label_create(s_root);
    lv_obj_remove_style_all(s_label);
    lv_obj_add_style(s_label, ui_style(UI_STYLE_BUBBLE_TEXT), 0);
    /* 用 WRAP 而不是旧的 DOTS：DOTS 只在单行末尾加省略号，多行/分页时会把
     * 最后一行的字按硬截断塞满，和这里的量高排版对不上。 */
    lv_label_set_long_mode(s_label, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_label, "");
    layout_label(lv_font_get_line_height(ui_fonts.body), ui_fonts.body);

    /* 进度条常驻但默认隐藏：隐藏对象不参与重绘，几乎没有开销，省得每页现建现删。 */
    s_progress_track = create_progress_bar(s_root, UI_COLOR_BUBBLE_INK, 40, PROGRESS_W);
    s_progress_fill = create_progress_bar(s_root, UI_COLOR_ACCENT, 210, 1);

    s_typer = lv_timer_create(typer_cb, TYPEWRITER_PERIOD_MS, NULL);
    lv_timer_pause(s_typer);

    /* 翻页计时器只跑一次就自停：auto_delete 必须关掉，否则 LVGL 会把 repeat_count
     * 用完的计时器直接 delete，后面就没得复用了。period 只是初值，page_begin()
     * 会按当前分页策略（每页字数/固定值）重新设。 */
    s_flip = lv_timer_create(flip_cb, PAGE_HOLD_DEFAULT_MS, NULL);
    lv_timer_set_auto_delete(s_flip, false);
    lv_timer_pause(s_flip);

    s_done = true;
    frame_show(false); /* 启动时没有台词：先整框隐藏，来第一条台词再显示 */
}

void ui_bubble_set_page_timing(uint32_t fixed_ms, uint32_t per_char_ms)
{
    /* 钳制集中放在 API 这层：bridge 下发什么值都进不来"0 秒闪页"或"5 分钟卡一页"。
     * fixed_ms==0 视为"没配置"，回默认值（而不是被下限钳成 1.5 s）。 */
    if (fixed_ms == 0) {
        fixed_ms = PAGE_HOLD_DEFAULT_MS;
    }
    if (fixed_ms < PAGE_HOLD_MIN_MS) {
        fixed_ms = PAGE_HOLD_MIN_MS;
    } else if (fixed_ms > PAGE_HOLD_MAX_MS) {
        fixed_ms = PAGE_HOLD_MAX_MS;
    }
    if (per_char_ms > PAGE_HOLD_PER_CHAR_MAX_MS) {
        per_char_ms = PAGE_HOLD_PER_CHAR_MAX_MS;
    }
    s_page_hold_ms = fixed_ms;
    s_page_per_char_ms = per_char_ms;

    /* 一行 INFO：上板时能直接确认"bridge 下发的配置到底生效没有"，省得和 bridge 互相猜。 */
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.bubble", "page timing: fixed %ums, per-char %ums (0 = off)",
                (unsigned)fixed_ms, (unsigned)per_char_ms);
}

/**
 * 选档：先看 body(16px) 能否单行放下；放不下再试 small(14px) 两行；还放不下就分页。
 * 量的是"整段文字的实际情况"而不是字数：中英文混排时同样字数占的宽度差一倍。
 */
static void select_fit(void)
{
    lv_point_t size;
    const int32_t body_h = lv_font_get_line_height(ui_fonts.body);
    const int32_t small_h = lv_font_get_line_height(ui_fonts.small);

    measure_span(0, s_len, ui_fonts.body, &size);
    if (size.x <= TEXT_W && size.y <= body_h) {
        s_fit.font = ui_fonts.body;
        s_fit.max_h = body_h;
        s_paged = false;
        return;
    }

    s_fit.font = ui_fonts.small;
    s_fit.max_h = BUBBLE_LINE_MAX * small_h;
    measure_span(0, s_len, ui_fonts.small, &size);
    s_paged = (size.x > TEXT_W || size.y > s_fit.max_h);
}

void ui_bubble_set_text(const char *utf8)
{
    if (s_root == NULL || s_label == NULL) {
        return;
    }
    if (utf8 == NULL) {
        ui_bubble_clear();
        return;
    }

    /* 新台词来了：先停掉旧台词的两个计时器，否则旧打字机/翻页器会往新气泡里写字。 */
    lv_timer_pause(s_typer);
    lv_timer_pause(s_flip);

    /* 按码点拷贝；放不下时在码点边界截断并补 "…"，绝不把汉字劈成两半。 */
    const size_t cap = TEXT_CAP - TEXT_TAIL_RESERVE;
    s_len = 0;
    while (utf8[s_len] != '\0' && s_len < cap) {
        const size_t n = utf8_seq_len((unsigned char)utf8[s_len]);
        if (s_len + n > cap) {
            break;
        }
        s_len += n;
    }
    const bool truncated = (utf8[s_len] != '\0');
    memcpy(s_full, utf8, s_len);
    if (truncated) {
        memcpy(&s_full[s_len], "…", 3);
        s_len += 3;
    }
    s_full[s_len] = '\0';

    if (s_len == 0) {
        ui_bubble_clear();
        return;
    }

    frame_show(true); /* 先显示整框，再排版（隐藏状态下量文字尺寸不受影响，但统一先显示更直观） */
    select_fit();
    s_cp_total = count_codepoints(s_len);
    s_cp_base = 0;
    s_page_no = 0;
    s_done = false;

    lv_timer_set_period(s_typer, s_paged ? TYPEWRITER_PERIOD_PAGED_MS : TYPEWRITER_PERIOD_MS);
    progress_show(s_paged);

    /* 日志留在 INFO：长台词出问题时（被截断 / 只显示一页）一句话就能定位是哪一档。 */
    dsh_hal_log(DSH_HAL_LOG_INFO, "ui.bubble", "%u B, %u cp -> %s%s", (unsigned)s_len,
                (unsigned)s_cp_total,
                (s_fit.font == ui_fonts.body) ? "body 16px/1 line"
                                              : (s_paged ? "small 14px/paged" : "small 14px/2 lines"),
                truncated ? " (truncated)" : "");

    page_begin(0);
    lv_timer_reset(s_typer);
    lv_timer_resume(s_typer);
}

void ui_bubble_clear(void)
{
    if (s_label == NULL) {
        return;
    }
    lv_timer_pause(s_typer);
    lv_timer_pause(s_flip);

    s_len = 0;
    s_page_start = 0;
    s_page_end = 0;
    s_shown = 0;
    s_cp_total = 0;
    s_cp_base = 0;
    s_cp_shown = 0;
    s_page_no = 0;
    s_paged = false;
    s_done = true;
    s_full[0] = '\0';

    lv_label_set_text(s_label, "");
    layout_label(lv_font_get_line_height(ui_fonts.body), ui_fonts.body);
    progress_show(false);
    frame_show(false); /* 没有台词：整框（底板+小尾巴+头像）一起隐藏 */
}

bool ui_bubble_is_typing(void)
{
    if (s_typer == NULL) {
        return false;
    }
    /* 分页台词在"打完一页等翻页"时也还没展示完，所以看 s_done 而不是打字机状态。 */
    return s_len > 0 && !s_done;
}

bool ui_bubble_visible(void)
{
    return s_root != NULL && !lv_obj_has_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}
