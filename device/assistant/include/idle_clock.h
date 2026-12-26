#ifndef IDLE_CLOCK_H
#define IDLE_CLOCK_H

/* 启动待机时间与天气常显模块（独立渲染线程 + 后台天气拉取线程） */
void idle_clock_start(void);

/* 通知模块是否处于语音交互会话中（1=对话中恢复正常亮度并让出屏幕，0=待机常显） */
void idle_clock_set_session(int active);

/* 触发一次立即重绘（例如配置热重载后） */
void idle_clock_force_redraw(void);

#endif
