/**
 * @file settings_page_license.c
 * @brief 「第三方组件」弹窗片段（被 settings_main.c include，不单独编译）
 *
 * 入口：设置 → 关于 →「第三方组件」（settings_page_about.c 挂行）。
 * 形态：**全屏**对话框（纯黑背景铺满 460x460）；左上角一个返回按钮
 * （列表视图 = 关闭回「关于」，详情视图 = 返回列表），不设底部按钮。
 * 滚动正文沿用「解除音量限制」警告弹窗的思路：
 *   - 正文按**段落拆成多个 label**（每个 label 行数少，滚动时只重排可见段落，
 *     不会出现"单个上万字符 label 每帧从头扫行"的卡顿）；
 *   - 列表与许可证详情是**两个容器**，切换只改可见性，不重建整份列表。
 * ⚠ 全屏层挂**屏幕层（lv_scr_act）**而不是 lv_layer_top：后者会让下层整屏
 *   每帧重绘，滚动掉到十几 fps（详见 license_dialog_create 的注释）。
 *
 * 内容全部**硬编码在本文件**（不读 SD 卡/分区，离线可用）：
 *   - OSS_ITEMS[]：项目清单（名称 / 中文说明 / 许可证短名 / 版权行 / 正文表）；
 *   - LIC_*[]：许可证正文（英文原文，按段落存放）。
 * 新增第三方库时：在 OSS_ITEMS 里加一项，复用已有 LIC_* 或新建一份正文表，
 * 并同步 ideas_and_exps/OPEN_SOURCE_LICENSES.md 的清单。
 *
 * ⚠ 本文件是 unity build 片段：不要加进 main/CMakeLists.txt。
 */

/* ------------------------------------------------------------------ */
/* 许可证正文（英文原文，硬编码）                                        */
/* ------------------------------------------------------------------ */
/* 约定：
 *   - 每个条目是正文容器里的一个 label（段落），heading=true 用黄色大字作
 *     小标题，其余用灰色小字；
 *   - 版权行不写进正文表：由 OSS_ITEMS 的 copyright 字段单独渲染在正文最前，
 *     这样同一份许可证正文可以被多个项目共享（Apache-2.0 只存一份）；
 *   - 段落内**不留硬换行**，交给 LVGL 按宽度自动折行（英文按空格断行），
 *     这样在任何宽度下排版都整齐；
 *   - 数组以 { NULL, false } 结尾。 */

typedef struct {
    const char *text;   /* 段落文本（英文原文） */
    bool heading;       /* true = 段落小标题（黄字、24px） */
} oss_para_t;

typedef struct {
    const char *name;       /* 项目名（列表行左侧 / 详情副标题） */
    const char *summary;    /* 中文说明（详情副标题下一行） */
    const char *license;    /* 许可证短名（列表行右侧 / 详情说明） */
    const char *copyright;  /* 版权行（详情正文第一段）；NULL = 无 */
    const oss_para_t *body; /* 许可证正文段落表（以 NULL 结尾） */
} oss_item_t;

/* MIT（不含版权行：版权归各项目自己） */
static const oss_para_t LIC_MIT[] = {
    { "MIT License", true },
    { "Permission is hereby granted, free of charge, to any person obtaining a copy "
      "of this software and associated documentation files (the \"Software\"), to deal "
      "in the Software without restriction, including without limitation the rights "
      "to use, copy, modify, merge, publish, distribute, sublicense, and/or sell "
      "copies of the Software, and to permit persons to whom the Software is "
      "furnished to do so, subject to the following conditions:", false },
    { "The above copyright notice and this permission notice shall be included in "
      "all copies or substantial portions of the Software.", false },
    { "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR "
      "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, "
      "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE "
      "AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER "
      "LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, "
      "OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE "
      "SOFTWARE.", false },
    { NULL, false },
};

/* Unlicense（公共领域）—— 本固件底层驱动/音频框架/蓝牙/USB/WAV 与字体脚本的许可。
   ⚠ 正文只用英文：这个弹窗的正文用 20px 内嵌字体 UI_SMALL_FONT，不含完整汉字。 */
static const oss_para_t LIC_UNLICENSE[] = {
    { "Unlicense (Public Domain)", true },
    { "This is free and unencumbered software released into the public domain.",
      false },
    { "Anyone is free to copy, modify, publish, use, compile, sell, or distribute "
      "this software, either in source code form or as a compiled binary, for any "
      "purpose, commercial or non-commercial, and by any means.", false },
    { "In jurisdictions that recognize copyright laws, the author or authors of "
      "this software dedicate any and all copyright interest in the software to "
      "the public domain. We make this dedication for the benefit of the public "
      "at large and to the detriment of our heirs and successors. We intend this "
      "dedication to be an overt act of relinquishment in perpetuity of all "
      "present and future rights to this software under copyright law.", false },
    { "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS "
      "OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, "
      "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE "
      "AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN "
      "ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION "
      "WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.", false },
    { "For more information, please refer to <https://unlicense.org>", false },
    { NULL, false },
};

/* BSD 3-Clause（Xiph.Org Foundation：libogg 与 Tremor 共用） */
static const oss_para_t LIC_BSD3[] = {
    { "BSD 3-Clause License", true },
    { "Redistribution and use in source and binary forms, with or without "
      "modification, are permitted provided that the following conditions are met:",
      false },
    { "- Redistributions of source code must retain the above copyright notice, this "
      "list of conditions and the following disclaimer.", false },
    { "- Redistributions in binary form must reproduce the above copyright notice, "
      "this list of conditions and the following disclaimer in the documentation "
      "and/or other materials provided with the distribution.", false },
    { "- Neither the name of the Xiph.org Foundation nor the names of its contributors "
      "may be used to endorse or promote products derived from this software without "
      "specific prior written permission.", false },
    { "THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS \"AS IS\" "
      "AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE "
      "IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE "
      "DISCLAIMED. IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS BE LIABLE FOR ANY "
      "DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES "
      "(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; "
      "LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON "
      "ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT "
      "(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS "
      "SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.", false },
    { NULL, false },
};

/* Apache License 2.0（ESP-IDF / 乐鑫组件 / 字体共用；版权行由项目各自提供） */
static const oss_para_t LIC_APACHE2[] = {
    { "Apache License 2.0", true },
    { "Version 2.0, January 2004", false },
    { "http://www.apache.org/licenses/", false },
    { "TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION", false },
    { "1. Definitions.", false },
    { "\"License\" shall mean the terms and conditions for use, reproduction, and "
      "distribution as defined by Sections 1 through 9 of this document.", false },
    { "\"Licensor\" shall mean the copyright owner or entity authorized by the "
      "copyright owner that is granting the License.", false },
    { "\"Legal Entity\" shall mean the union of the acting entity and all other "
      "entities that control, are controlled by, or are under common control with "
      "that entity. For the purposes of this definition, \"control\" means (i) the "
      "power, direct or indirect, to cause the direction or management of such "
      "entity, whether by contract or otherwise, or (ii) ownership of fifty percent "
      "(50%) or more of the outstanding shares, or (iii) beneficial ownership of "
      "such entity.", false },
    { "\"You\" (or \"Your\") shall mean an individual or Legal Entity exercising "
      "permissions granted by this License.", false },
    { "\"Source\" form shall mean the preferred form for making modifications, "
      "including but not limited to software source code, documentation source, and "
      "configuration files.", false },
    { "\"Object\" form shall mean any form resulting from mechanical transformation "
      "or translation of a Source form, including but not limited to compiled object "
      "code, generated documentation, and conversions to other media types.", false },
    { "\"Work\" shall mean the work of authorship, whether in Source or Object form, "
      "made available under the License, as indicated by a copyright notice that is "
      "included in or attached to the work (an example is provided in the Appendix "
      "below).", false },
    { "\"Derivative Works\" shall mean any work, whether in Source or Object form, "
      "that is based on (or derived from) the Work and for which the editorial "
      "revisions, annotations, elaborations, or other modifications represent, as a "
      "whole, an original work of authorship. For the purposes of this License, "
      "Derivative Works shall not include works that remain separable from, or "
      "merely link (or bind by name) to the interfaces of, the Work and Derivative "
      "Works thereof.", false },
    { "\"Contribution\" shall mean any work of authorship, including the original "
      "version of the Work and any modifications or additions to that Work or "
      "Derivative Works thereof, that is intentionally submitted to Licensor for "
      "inclusion in the Work by the copyright owner or by an individual or Legal "
      "Entity authorized to submit on behalf of the copyright owner. For the "
      "purposes of this definition, \"submitted\" means any form of electronic, "
      "verbal, or written communication sent to the Licensor or its representatives, "
      "including but not limited to communication on electronic mailing lists, "
      "source code control systems, and issue tracking systems that are managed by, "
      "or on behalf of, the Licensor for the purpose of discussing and improving the "
      "Work, but excluding communication that is conspicuously marked or otherwise "
      "designated in writing by the copyright owner as \"Not a Contribution.\"",
      false },
    { "\"Contributor\" shall mean Licensor and any individual or Legal Entity on "
      "behalf of whom a Contribution has been received by Licensor and subsequently "
      "incorporated within the Work.", false },
    { "2. Grant of Copyright License. Subject to the terms and conditions of this "
      "License, each Contributor hereby grants to You a perpetual, worldwide, "
      "non-exclusive, no-charge, royalty-free, irrevocable copyright license to "
      "reproduce, prepare Derivative Works of, publicly display, publicly perform, "
      "sublicense, and distribute the Work and such Derivative Works in Source or "
      "Object form.", false },
    { "3. Grant of Patent License. Subject to the terms and conditions of this "
      "License, each Contributor hereby grants to You a perpetual, worldwide, "
      "non-exclusive, no-charge, royalty-free, irrevocable (except as stated in this "
      "section) patent license to make, have made, use, offer to sell, sell, import, "
      "and otherwise transfer the Work, where such license applies only to those "
      "patent claims licensable by such Contributor that are necessarily infringed "
      "by their Contribution(s) alone or by combination of their Contribution(s) "
      "with the Work to which such Contribution(s) was submitted. If You institute "
      "patent litigation against any entity (including a cross-claim or counterclaim "
      "in a lawsuit) alleging that the Work or a Contribution incorporated within "
      "the Work constitutes direct or contributory patent infringement, then any "
      "patent licenses granted to You under this License for that Work shall "
      "terminate as of the date such litigation is filed.", false },
    { "4. Redistribution. You may reproduce and distribute copies of the Work or "
      "Derivative Works thereof in any medium, with or without modifications, and in "
      "Source or Object form, provided that You meet the following conditions:",
      false },
    { "(a) You must give any other recipients of the Work or Derivative Works a copy "
      "of this License; and", false },
    { "(b) You must cause any modified files to carry prominent notices stating that "
      "You changed the files; and", false },
    { "(c) You must retain, in the Source form of any Derivative Works that You "
      "distribute, all copyright, patent, trademark, and attribution notices from "
      "the Source form of the Work, excluding those notices that do not pertain to "
      "any part of the Derivative Works; and", false },
    { "(d) If the Work includes a \"NOTICE\" text file as part of its distribution, "
      "then any Derivative Works that You distribute must include a readable copy of "
      "the attribution notices contained within such NOTICE file, excluding those "
      "notices that do not pertain to any part of the Derivative Works, in at least "
      "one of the following places: within a NOTICE text file distributed as part of "
      "the Derivative Works; within the Source form or documentation, if provided "
      "along with the Derivative Works; or, within a display generated by the "
      "Derivative Works, if and wherever such third-party notices normally appear. "
      "The contents of the NOTICE file are for informational purposes only and do "
      "not modify the License. You may add Your own attribution notices within "
      "Derivative Works that You distribute, alongside or as an addendum to the "
      "NOTICE text from the Work, provided that such additional attribution notices "
      "cannot be construed as modifying the License.", false },
    { "You may add Your own copyright statement to Your modifications and may "
      "provide additional or different license terms and conditions for use, "
      "reproduction, or distribution of Your modifications, or for any such "
      "Derivative Works as a whole, provided Your use, reproduction, and "
      "distribution of the Work otherwise complies with the conditions stated in "
      "this License.", false },
    { "5. Submission of Contributions. Unless You explicitly state otherwise, any "
      "Contribution intentionally submitted for inclusion in the Work by You to the "
      "Licensor shall be under the terms and conditions of this License, without any "
      "additional terms or conditions. Notwithstanding the above, nothing herein "
      "shall supersede or modify the terms of any separate license agreement you may "
      "have executed with Licensor regarding such Contributions.", false },
    { "6. Trademarks. This License does not grant permission to use the trade names, "
      "trademarks, service marks, or product names of the Licensor, except as "
      "required for reasonable and customary use in describing the origin of the "
      "Work and reproducing the content of the NOTICE file.", false },
    { "7. Disclaimer of Warranty. Unless required by applicable law or agreed to in "
      "writing, Licensor provides the Work (and each Contributor provides its "
      "Contributions) on an \"AS IS\" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY "
      "KIND, either express or implied, including, without limitation, any warranties "
      "or conditions of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A "
      "PARTICULAR PURPOSE. You are solely responsible for determining the "
      "appropriateness of using or redistributing the Work and assume any risks "
      "associated with Your exercise of permissions under this License.", false },
    { "8. Limitation of Liability. In no event and under no legal theory, whether in "
      "tort (including negligence), contract, or otherwise, unless required by "
      "applicable law (such as deliberate and grossly negligent acts) or agreed to in "
      "writing, shall any Contributor be liable to You for damages, including any "
      "direct, indirect, special, incidental, or consequential damages of any "
      "character arising as a result of this License or out of the use or inability "
      "to use the Work (including but not limited to damages for loss of goodwill, "
      "work stoppage, computer failure or malfunction, or any and all other "
      "commercial damages or losses), even if such Contributor has been advised of "
      "the possibility of such damages.", false },
    { "9. Accepting Warranty or Additional Liability. While redistributing the Work "
      "or Derivative Works thereof, You may choose to offer, and charge a fee for, "
      "acceptance of support, warranty, indemnity, or other liability obligations "
      "and/or rights consistent with this License. However, in accepting such "
      "obligations, You may act only on Your own behalf and on Your sole "
      "responsibility, not on behalf of any other Contributor, and only if You agree "
      "to indemnify, defend, and hold each Contributor harmless for any liability "
      "incurred by, or claims asserted against, such Contributor by reason of your "
      "accepting any such warranty or additional liability.", false },
    { "END OF TERMS AND CONDITIONS", false },
    { "APPENDIX: How to apply the Apache License to your work.", false },
    { "To apply the Apache License to your work, attach the following boilerplate "
      "notice, with the fields enclosed by brackets \"[]\" replaced with your own "
      "identifying information. (Don't include the brackets!) The text should be "
      "enclosed in the appropriate comment syntax for the file format. We also "
      "recommend that a file or class name and description of purpose be included on "
      "the same \"printed page\" as the copyright notice for easier identification "
      "within third-party archives.", false },
    { "Copyright [yyyy] [name of copyright owner]", false },
    { "Licensed under the Apache License, Version 2.0 (the \"License\"); you may not "
      "use this file except in compliance with the License. You may obtain a copy of "
      "the License at", false },
    { "http://www.apache.org/licenses/LICENSE-2.0", false },
    { "Unless required by applicable law or agreed to in writing, software "
      "distributed under the License is distributed on an \"AS IS\" BASIS, WITHOUT "
      "WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the "
      "License for the specific language governing permissions and limitations under "
      "the License.", false },
    { NULL, false },
};

/* CC0 1.0（minimp3；官方 deed 摘要 + 全文链接）
   ⚠ 正文一律英文：许可证正文用 20px 内嵌小字体（不含全部汉字），
   写中文会缺字，所以这里不出现中文。 */
static const oss_para_t LIC_CC0[] = {
    { "CC0 1.0 Universal (Public Domain Dedication)", true },
    { "To the extent possible under law, the author(s) have dedicated all copyright "
      "and related and neighboring rights to this software to the public domain "
      "worldwide. This software is distributed without any warranty.", false },
    { "You can copy, modify, distribute and perform the work, even for commercial "
      "purposes, all without asking permission.", false },
    { "The full legal text is available at "
      "https://creativecommons.org/publicdomain/zero/1.0/", false },
    { NULL, false },
};

/* dr_flac 是双许可（Public Domain / Unlicense 或 MIT-0，任选其一）：
   两段正文放在同一张表里，用户可以同时看到两种选择 */
static const oss_para_t LIC_DR_FLAC[] = {
    { "Public Domain（Unlicense）", true },
    { "This is free and unencumbered software released into the public domain.",
      false },
    { "Anyone is free to copy, modify, publish, use, compile, sell, or distribute "
      "this software, either in source code form or as a compiled binary, for any "
      "purpose, commercial or non-commercial, and by any means.", false },
    { "In jurisdictions that recognize copyright laws, the author or authors of this "
      "software dedicate any and all copyright interest in the software to the "
      "public domain. We make this dedication for the benefit of the public at large "
      "and to the detriment of our heirs and successors. We intend this dedication "
      "to be an overt act of relinquishment in perpetuity of all present and future "
      "rights to this software under copyright law.", false },
    { "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR "
      "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, "
      "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE "
      "AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN "
      "ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION "
      "WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.", false },
    { "For more information, please refer to <http://unlicense.org/>", false },
    { "MIT No Attribution（MIT-0）", true },
    { "Permission is hereby granted, free of charge, to any person obtaining a copy "
      "of this software and associated documentation files (the \"Software\"), to "
      "deal in the Software without restriction, including without limitation the "
      "rights to use, copy, modify, merge, publish, distribute, sublicense, and/or "
      "sell copies of the Software, and to permit persons to whom the Software is "
      "furnished to do so.", false },
    { "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR "
      "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, "
      "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE "
      "AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER "
      "LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, "
      "OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE "
      "SOFTWARE.", false },
    { NULL, false },
};

/* RealNetworks Public Source License 1.0（Helix AAC 解码器）
   RPSL 第 2.1(e) 条要求：以二进制形式分发时，必须在该"about"处（其他版权
   声明所在位置）放 **Exhibit A 的 Object Code Notice**，并声明源代码按 RPSL
   可得及获取位置。这里只收这三段；RPSL 全文 518 行（约 30KB）在源码
   `components/libhelix-aac/LICENSE.RPSL`，塞进固件白占 flash，故给出路径。 */
static const oss_para_t LIC_RPSL[] = {
    { "RealNetworks Public Source License 1.0 (RPSL)", true },
    { "Rev. Date October 28, 2002. The AAC decoder (libhelix-aac) is licensed "
      "under the RealNetworks Public Source License 1.0, or alternatively the "
      "RealNetworks Community Source License 1.0 (RCSL).", false },
    { "Object Code Notice: Helix DNA Client technology included. Copyright (c) "
      "RealNetworks, Inc., 1995-2002. All rights reserved.", false },
    { "Source Code Availability: the complete Source Code of the Helix AAC "
      "decoder is available under the terms of the RPSL in this project's "
      "source repository, directory components/libhelix-aac/ (project home: "
      "https://gitee.com/ZYFDroid/night-player-fake-pod-nano; vendored from "
      "https://gitee.com/open-vela/external_libhelix-aac). The full RPSL text "
      "is in components/libhelix-aac/LICENSE.RPSL.", false },
    { "Under the RPSL, Modifications must be made available in Source Code "
      "form, and all copyright, license and disclaimer notices must be "
      "retained.", false },
    { NULL, false },
};

/* Espressif Modified MIT License（esp_audio_codec，2026-11 新增）
   ⚠ 这**不是**标准 MIT：只允许与乐鑫产品一起使用，禁止把源码/二进制再分发
   到非乐鑫平台。该组件以预编译库形式提供（managed_components/ 不入库），
   固件内这段声明是最终用户唯一能看到许可证的地方，不要删。
   版权行由 OSS_ITEMS 的 copyright 字段提供（与其他表一致）。 */
static const oss_para_t LIC_ESPRESSIF_MODIFIED_MIT[] = {
    { "Espressif Modified MIT License", true },
    { "Permission is hereby granted for use EXCLUSIVELY with Espressif Systems "
      "products. This includes the right to use, copy, modify, merge, publish, "
      "distribute, and sublicense the Software, subject to the following "
      "conditions:", false },
    { "1. This Software MUST BE USED IN CONJUNCTION WITH ESPRESSIF SYSTEMS "
      "PRODUCTS.", false },
    { "2. The above copyright notice and this permission notice shall be included "
      "in all copies or substantial portions of the Software.", false },
    { "3. Redistribution of the Software in source or binary form FOR USE WITH "
      "NON-ESPRESSIF PRODUCTS is strictly prohibited.", false },
    { "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS "
      "OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF "
      "MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. "
      "IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY "
      "CLAIM, DAMAGES, OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, "
      "TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE "
      "SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.", false },
    { "SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT", false },
    { NULL, false },
};

/* ------------------------------------------------------------------ */
/* 项目清单（顺序即列表顺序：解码库在前，框架/工具在后）                 */
/* ------------------------------------------------------------------ */

#define OSS_ITEM_COUNT  (sizeof(OSS_ITEMS) / sizeof(OSS_ITEMS[0]))

static const oss_item_t OSS_ITEMS[] = {
    /* ---- 音频解码（本固件直接链接进来的第三方单文件库/组件） ---- */
    { "dr_flac", "FLAC 解码库（v0.13.5）", "Public Domain / MIT-0",
      "Copyright 2023 David Reid", LIC_DR_FLAC },
    { "libogg", "Ogg 容器库（Xiph.Org）", "BSD-3-Clause",
      "Copyright (c) 2002, Xiph.org Foundation", LIC_BSD3 },
    { "Tremor", "Ogg Vorbis 定点解码（libvorbisidec）", "BSD-3-Clause",
      "Copyright (c) 2002, Xiph.org Foundation", LIC_BSD3 },
    { "minimp3", "MP3 解码库", "CC0 1.0",
      "作者：lieff 等（github.com/lieff/minimp3）", LIC_CC0 },
    { "libhelix-aac", "AAC-LC 定点解码（m4a/aac，Helix DNA Client）",
      "RPSL-1.0 / RCSL-1.0",
      "Copyright (c) 1995-2002 RealNetworks, Inc. All rights reserved.",
      LIC_RPSL },

    /* ---- 界面与框架 ---- */
    { "LVGL", "图形界面库（v9.4.0）", "MIT",
      "Copyright (c) 2025 LVGL Kft", LIC_MIT },
    { "ESP-IDF", "乐鑫 IoT 开发框架（v6.1）", "Apache-2.0",
      "Copyright 2015-2026 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "FreeRTOS", "实时操作系统内核", "MIT",
      "Copyright (C) 2020 Amazon.com, Inc. or its affiliates", LIC_MIT },

    /* ---- 乐鑫组件（托管依赖 + 本地 fork/驱动） ---- */
    { "esp_audio_codec", "A2DP SBC/AAC 编解码（表世界蓝牙发送）",
      "Espressif Modified MIT",
      "Copyright (c) 2025 Espressif Systems (Shanghai) CO., LTD",
      LIC_ESPRESSIF_MODIFIED_MIT },
    { "esp-dsp", "DSP 数学库（蓝牙重采样）", "Apache-2.0",
      "Copyright 2018-2024 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "esp_jpeg", "JPEG 解码库（封面）", "Apache-2.0",
      "Copyright 2015-2024 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "esp_lcd_touch", "触摸屏框架", "Apache-2.0",
      "Copyright 2021-2024 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "esp_lcd_qspi_amoled", "QSPI AMOLED 显示驱动（本地组件）", "Apache-2.0",
      "Copyright 2023 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "esp_lcd_touch_cst820 / cst816 / chsc6417", "触摸驱动（本地组件）", "Apache-2.0",
      "Copyright 2015-2023 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "esp_tinyusb", "USB 设备框架（仅里世界固件）", "Apache-2.0",
      "Copyright 2020-2024 Espressif Systems (Shanghai) CO LTD", LIC_APACHE2 },
    { "TinyUSB", "USB 设备栈（仅里世界固件）", "MIT",
      "Copyright (c) 2012-2026, hathach (tinyusb.org); includes UAC2 descriptor "
      "templates by HiFiPhile (MIT)", LIC_MIT },

    /* ---- 资源与自身 ---- */
    { "Droid Sans Fallback", "系统字体（NPF 字库来源）", "Apache-2.0",
      "Copyright (C) 2012 The Android Open Source Project", LIC_APACHE2 },
    { "Harmonia_Player（应用层）",
      "本固件：界面/操作/播放逻辑、音乐库、文档、工具", "MIT",
      "Copyright (c) 2026 ZYFDroid", LIC_MIT },
    { "Harmonia_Player（底层）",
      "本固件：硬件驱动/音频框架/蓝牙/USB/WAV、字体脚本", "Unlicense",
      "Copyright (c) 2026 ZYFDroid; 2026 sAkura-IO", LIC_UNLICENSE },
};

/* ------------------------------------------------------------------ */
/* 弹窗布局参数（**全屏**对话框：盖满 460x460，左上角返回 / 关闭）      */
/* ------------------------------------------------------------------ */

#define LICENSE_BODY_X      14      /* 滚动容器左右边距 */
#define LICENSE_BODY_W      (EXAMPLE_LCD_H_RES - LICENSE_BODY_X * 2)  /* 432 */
#define LICENSE_LIST_Y      56      /* 列表容器顶部：标题下方，无副标题 */
#define LICENSE_LIST_H      (EXAMPLE_LCD_V_RES - LICENSE_LIST_Y - 14)  /* 390 */
#define LICENSE_DETAIL_Y    82      /* 详情容器顶部：项目名下方 */
#define LICENSE_DETAIL_H    (EXAMPLE_LCD_V_RES - LICENSE_DETAIL_Y - 14) /* 364 */

#define LICENSE_ROW_BG      lv_color_hex(0x262626)   /* 列表行卡片 */
#define LICENSE_BODY_BG     lv_color_hex(0x1A1A1A)   /* 滚动区底 */

/* 详情视图"当前无内容"标记（0xFFFFFFFF = 无） */
#define LICENSE_NO_ITEM     0xFFFFFFFFu

/* ------------------------------------------------------------------ */
/* 弹窗状态                                                             */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_license_mask      = NULL;  /* 全屏根；NULL = 未创建 */
static lv_obj_t *s_license_sub       = NULL;  /* 详情视图顶部：项目名（列表视图隐藏） */
static lv_obj_t *s_license_list      = NULL;  /* 项目列表滚动容器 */
static lv_obj_t *s_license_detail    = NULL;  /* 许可证正文滚动容器 */
static lv_obj_t *s_license_back_btn  = NULL;  /* 左上角：列表=关闭 / 详情=返回列表 */
static bool      s_license_in_detail = false; /* true = 当前显示的是许可证详情 */
static uint32_t  s_license_detail_idx = LICENSE_NO_ITEM;  /* 详情当前项目（缓存） */

/* 本弹窗里的跑马灯 label（各项目名 + 详情项目名）：
   打开时启用、关闭时抑制，避免隐藏的 label 继续跑动画。 */
static lv_obj_t *s_license_marquee[OSS_ITEM_COUNT + 2];
static uint32_t  s_license_marquee_cnt = 0;

/* 详情视图（定义在下方"视图切换"段，列表行点击时调用） */
static void license_show_detail(uint32_t idx);

/* ------------------------------------------------------------------ */
/* 跑马灯（与目录/歌曲列表同一套全局节奏，见 core/ui/global_style.h）   */
/* ------------------------------------------------------------------ */

/* 登记一个跑马灯 label（创建时调用一次）：只对超宽文本真正滚动，
   短文本按普通居中/左对齐显示。 */
static void license_marquee_add(lv_obj_t *lbl)
{
    if (s_license_marquee_cnt >= (uint32_t)(OSS_ITEM_COUNT + 2)) {
        return;
    }
    s_license_marquee[s_license_marquee_cnt++] = lbl;
    global_style_marquee_attach(lbl);
}

/* 打开/关闭弹窗时统一启用/抑制本弹窗的跑马灯。
   关闭时切 CLIP 并用 set_suppressed 登记，避免隐藏的 label 继续跑动画
   （隐藏对象不绘制，但动画仍会每帧触发失效计算）。 */
static void license_marquee_enable(bool on)
{
    for (uint32_t i = 0; i < s_license_marquee_cnt; i++) {
        lv_label_set_long_mode(s_license_marquee[i],
                               on ? LV_LABEL_LONG_SCROLL_CIRCULAR
                                  : LV_LABEL_LONG_CLIP);
        global_style_marquee_set_suppressed(s_license_marquee[i], !on);
        if (on) {
            global_style_marquee_attach(s_license_marquee[i]);
        }
    }
}

/* 列表/详情滚动：滚动期间统一暂停跑马灯（与 virtual_list 完全一致） */
static void license_scroll_begin_cb(lv_event_t *e)
{
    (void)e;
    global_style_marquee_set_scroll_active(true);
}

static void license_scroll_end_cb(lv_event_t *e)
{
    (void)e;
    global_style_marquee_set_scroll_active(false);
}

/* ------------------------------------------------------------------ */
/* 列表行                                                               */
/* ------------------------------------------------------------------ */

/* 行点击：切到该项目的许可证全文视图 */
static void license_row_cb(lv_event_t *e)
{
    uint32_t idx = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= OSS_ITEM_COUNT) {
        return;
    }
    license_show_detail(idx);
}

/* 创建一行：项目名（白，左）+ 许可证短名（灰，右）+ 箭头。
    行高自适应（LV_SIZE_CONTENT），两行文字的纵向排布交给 flex。 */
static void license_row_add(uint32_t idx)
{
    const oss_item_t *item = &OSS_ITEMS[idx];

    lv_obj_t *row = lv_obj_create(s_license_list);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, LICENSE_ROW_BG, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    /* 按下黄色高亮（与设置菜单行一致） */
    lv_obj_set_style_bg_color(row, CARD_PRESS_COLOR, LV_STATE_PRESSED);
    lv_obj_set_style_pad_left(row, 12, 0);
    lv_obj_set_style_pad_right(row, 12, 0);
    lv_obj_set_style_pad_top(row, 10, 0);
    lv_obj_set_style_pad_bottom(row, 10, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, item->name);
    lv_obj_set_style_text_font(name, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(name, TEXT_COLOR, 0);
    /* 项目名可能比剩余宽度长：跑马灯（与目录/歌曲列表同一套全局节奏） */
    lv_label_set_long_mode(name, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_flex_grow(name, 1);
    license_marquee_add(name);

    lv_obj_t *lic = lv_label_create(row);
    lv_label_set_text(lic, item->license);
    lv_obj_set_style_text_font(lic, UI_SMALL_FONT, 0);
    lv_obj_set_style_text_color(lic, TEXT_DIM_COLOR, 0);
    lv_label_set_long_mode(lic, LV_LABEL_LONG_CLIP);

    lv_obj_t *arrow = lv_label_create(row);
    lv_label_set_text(arrow, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_font(arrow, ICON_FONT, 0);
    lv_obj_set_style_text_color(arrow, TEXT_DIM_COLOR, 0);

    lv_obj_add_event_cb(row, license_row_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)idx);
}

/* ------------------------------------------------------------------ */
/* 视图切换                                                             */
/* ------------------------------------------------------------------ */

/* 回到列表视图：列表容器显示、详情容器隐藏；顶部只留对话框标题 */
static void license_show_list(void)
{
    s_license_in_detail = false;
    lv_obj_add_flag(s_license_sub, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_license_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_license_detail, LV_OBJ_FLAG_HIDDEN);

    lv_obj_set_size(s_license_list, LICENSE_BODY_W, LICENSE_LIST_H);
    lv_obj_align(s_license_list, LV_ALIGN_TOP_MID, 0, LICENSE_LIST_Y);
}

/* 详情正文用的小工具：整宽 + 自动换行（信息行不用跑马灯，靠 wrap 兜底） */
static lv_obj_t *license_wrap_label(lv_obj_t *parent, const char *text,
                                    const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_width(lbl, lv_pct(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    return lbl;
}

/* 详情视图：顶部只显示组件名；"是什么 / 什么协议 / 作者"等信息放在滚动容器
    开头（自动换行），后面接许可证全文。
    同一项目重复进入时直接复用已构建的正文（避免重建一遍长文本）。 */
static void license_show_detail(uint32_t idx)
{
    const oss_item_t *item = &OSS_ITEMS[idx];

    lv_obj_set_size(s_license_detail, LICENSE_BODY_W, LICENSE_DETAIL_H);
    lv_obj_align(s_license_detail, LV_ALIGN_TOP_MID, 0, LICENSE_DETAIL_Y);

    if (s_license_detail_idx != idx) {
        lv_obj_clean(s_license_detail);

        /* 1. 组件是什么（中文说明，完整字体） */
        license_wrap_label(s_license_detail, item->summary,
                           UI_SYSTEM_FONT, TEXT_COLOR);

        /* 2. 什么协议（中文"许可证："需要完整字体） */
        char lic_buf[96];
        snprintf(lic_buf, sizeof(lic_buf), "许可证：%s", item->license);
        license_wrap_label(s_license_detail, lic_buf,
                           UI_SYSTEM_FONT, TEXT_DIM_COLOR);

        /* 3. 作者 / 版权行（英文小字） */
        if (item->copyright != NULL) {
            license_wrap_label(s_license_detail, item->copyright,
                               UI_SMALL_FONT, TEXT_DIM_COLOR);
        }

        /* 4. 许可证正文：逐段落建 label（滚动性能的关键，见文件头） */
        for (const oss_para_t *p = item->body; p->text != NULL; p++) {
            lv_obj_t *lbl = license_wrap_label(s_license_detail, p->text,
                                               p->heading ? UI_SYSTEM_FONT
                                                          : UI_SMALL_FONT,
                                               p->heading ? TEXT_HL_COLOR
                                                          : TEXT_DIM_COLOR);
            lv_obj_set_style_pad_top(lbl, 6, 0);   /* 段落小标题上方留呼吸位 */
        }

        lv_obj_update_layout(s_license_detail);
        lv_obj_scroll_to_y(s_license_detail, 0, LV_ANIM_OFF);
        s_license_detail_idx = idx;
        ESP_LOGI(TAG, "license detail built: %s", item->name);
    }

    lv_obj_add_flag(s_license_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_license_detail, LV_OBJ_FLAG_HIDDEN);
    s_license_in_detail = true;

    /* 顶部只显示组件名（黄色，超宽跑马灯） */
    lv_label_set_text(s_license_sub, item->name);
    lv_obj_set_style_text_color(s_license_sub, TEXT_HL_COLOR, 0);
    lv_obj_set_style_text_font(s_license_sub, UI_SYSTEM_FONT, 0);
    lv_obj_clear_flag(s_license_sub, LV_OBJ_FLAG_HIDDEN);
}

/* ------------------------------------------------------------------ */
/* 弹窗构建与开关                                                       */
/* ------------------------------------------------------------------ */

static void license_dialog_close(void);

/* 左上角返回按钮：详情视图 = 返回列表；列表视图 = 关闭对话框。
   全屏对话框不设底部「关闭」按钮，退出统一走这里。 */
static void license_back_cb(lv_event_t *e)
{
    (void)e;
    if (s_license_in_detail) {
        license_show_list();
    } else {
        license_dialog_close();
    }
}

/* 返回按钮（左上角图标，始终显示） */
static lv_obj_t *license_back_icon_create(lv_obj_t *parent)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, 48, 48);
    lv_obj_set_pos(btn, 8, 8);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x333333), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *icon = lv_label_create(btn);
    lv_label_set_text(icon, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(icon, ICON_FONT, 0);
    lv_obj_set_style_text_color(icon, TEXT_COLOR, 0);
    lv_obj_center(icon);
    return btn;
}

/* 滚动容器通用样式：深灰底 + 圆角 + 纵向滚动 + flex 纵向排列。
   尺寸/位置由 license_show_list() / license_show_detail() 按视图设置。 */
static void license_scroll_cont_style(lv_obj_t *cont)
{
    lv_obj_set_style_bg_color(cont, LICENSE_BODY_BG, 0);
    lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cont, 10, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 10, 0);
    lv_obj_set_style_pad_row(cont, 8, 0);
    lv_obj_set_scroll_dir(cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_ON);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x444444), LV_PART_SCROLLBAR);
    lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    /* 滚动期间统一暂停跑马灯（与目录/歌曲列表同一套规则） */
    lv_obj_add_event_cb(cont, license_scroll_begin_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(cont, license_scroll_end_cb, LV_EVENT_SCROLL_END, NULL);
}

/* 首次打开时构建整个弹窗（**全屏**，直接挂屏幕层）。
   ⚠ 不能挂 lv_layer_top()：LVGL 的覆盖判定 lv_refr_get_top_obj() 只在当前屏幕
   的子对象树里查找"完全盖住绘制块的顶层不透明对象"，顶层对象不在其中，于是
   每个绘制块都要把被盖住的下层整屏重画一遍，滚动会掉到十几 fps（与
   ui/bt_settings.c 同一坑，见 DONE_PLANS.md 第 38 点）。挂屏幕层后本弹窗的
   全屏不透明背景就是覆盖对象，下层设置菜单/主界面一律跳过。
   关闭只隐藏本层，设置菜单保持原页面（关闭后回到「关于」页）。 */
static void license_dialog_create(void)
{
    lv_obj_t *root = lv_obj_create(lv_scr_act());
    s_license_mask = root;
    lv_obj_set_size(root, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_color(root, MENU_BG_COLOR, 0);   /* 纯黑，与设置菜单一致 */
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_radius(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_move_foreground(root);   /* 置顶：盖住设置菜单外壳/状态栏 */

    /* 返回 / 关闭：左上角图标，始终显示（列表=关闭，详情=返回列表） */
    s_license_back_btn = license_back_icon_create(root);
    lv_obj_add_event_cb(s_license_back_btn, license_back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = lv_label_create(root);
    lv_label_set_text(title, "第三方组件");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, TEXT_COLOR, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    /* 详情视图顶部：只显示组件名（列表视图隐藏；超宽跑马灯） */
    s_license_sub = lv_label_create(root);
    lv_obj_set_width(s_license_sub, LICENSE_BODY_W);
    lv_obj_set_style_text_align(s_license_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_license_sub, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(s_license_sub, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_license_sub, TEXT_HL_COLOR, 0);
    lv_obj_align(s_license_sub, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_add_flag(s_license_sub, LV_OBJ_FLAG_HIDDEN);
    license_marquee_add(s_license_sub);

    /* 项目列表容器（只建一次，返回列表时复用） */
    s_license_list = lv_obj_create(root);
    license_scroll_cont_style(s_license_list);
    for (uint32_t i = 0; i < OSS_ITEM_COUNT; i++) {
        license_row_add(i);
    }

    /* 许可证正文容器（首次点进某项目时才填充） */
    s_license_detail = lv_obj_create(root);
    license_scroll_cont_style(s_license_detail);
    lv_obj_set_style_pad_row(s_license_detail, 10, 0);
    lv_obj_add_flag(s_license_detail, LV_OBJ_FLAG_HIDDEN);

    /* 初始进入列表视图（同时设置列表位置/尺寸并隐藏顶部项目名） */
    license_show_list();

    ESP_LOGI(TAG, "license dialog created (%u open-source items)",
             (unsigned)OSS_ITEM_COUNT);
}

/* 关闭：隐藏全屏层并清空详情正文（释放长文本；列表保留，下次打开秒开） */
static void license_dialog_close(void)
{
    if (s_license_mask == NULL) {
        return;
    }
    lv_obj_add_flag(s_license_mask, LV_OBJ_FLAG_HIDDEN);
    if (s_license_detail != NULL) {
        lv_obj_clean(s_license_detail);
    }
    s_license_detail_idx = LICENSE_NO_ITEM;
    s_license_in_detail = false;
    /* 停掉跑马灯（隐藏对象不绘制，但动画仍会每帧算失效）并复位滚动暂停标志 */
    license_marquee_enable(false);
    global_style_marquee_set_scroll_active(false);
    ESP_LOGI(TAG, "license dialog closed");
}

/* 打开（settings_page_about.c 的入口行调用）：首次懒创建，始终从列表开始 */
static void license_dialog_show(void)
{
    if (s_license_mask == NULL) {
        license_dialog_create();
    }
    if (s_license_mask == NULL) {
        return;
    }
    license_show_list();
    license_marquee_enable(true);
    lv_obj_clear_flag(s_license_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_license_mask);   /* 每次打开都置顶（菜单可能后建） */
    ESP_LOGI(TAG, "license dialog shown");
}
