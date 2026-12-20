// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;

namespace NightPlayerInstaller.Core
{
    /// <summary>
    /// 极简 JSON 解析器（只解析，不序列化）。
    /// 不引 System.Web.Extensions：那个程序集依赖 System.Web，WPF 的 XAML 编译阶段解析不到。
    /// 解析结果：Dictionary&lt;string,object&gt; / List&lt;object&gt; / string / long / double / bool / null。
    /// </summary>
    public static class JsonParser
    {
        public static object Parse(string text)
        {
            if (text == null) throw new ArgumentNullException(nameof(text));
            var parser = new Parser(text);
            object value = parser.ParseValue();
            parser.SkipWhitespace();
            if (!parser.AtEnd) throw parser.Error("JSON 结尾有多余内容");
            return value;
        }

        private sealed class Parser
        {
            private readonly string _text;
            private int _pos;

            public Parser(string text)
            {
                _text = text;
            }

            public bool AtEnd => _pos >= _text.Length;

            public Exception Error(string message)
            {
                return new FormatException($"{message}（位置 {_pos}）");
            }

            public void SkipWhitespace()
            {
                while (_pos < _text.Length)
                {
                    char c = _text[_pos];
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') _pos++;
                    else break;
                }
            }

            public object ParseValue()
            {
                SkipWhitespace();
                if (AtEnd) throw Error("JSON 意外结束");
                char c = _text[_pos];
                switch (c)
                {
                    case '{': return ParseObject();
                    case '[': return ParseArray();
                    case '"': return ParseString();
                    case 't': Expect("true"); return true;
                    case 'f': Expect("false"); return false;
                    case 'n': Expect("null"); return null;
                    default: return ParseNumber();
                }
            }

            private Dictionary<string, object> ParseObject()
            {
                var map = new Dictionary<string, object>(StringComparer.Ordinal);
                _pos++; // {
                SkipWhitespace();
                if (!AtEnd && _text[_pos] == '}')
                {
                    _pos++;
                    return map;
                }
                while (true)
                {
                    SkipWhitespace();
                    if (AtEnd || _text[_pos] != '"') throw Error("对象的键必须是字符串");
                    string key = ParseString();
                    SkipWhitespace();
                    if (AtEnd || _text[_pos] != ':') throw Error("缺少 ':'");
                    _pos++;
                    map[key] = ParseValue();
                    SkipWhitespace();
                    if (AtEnd) throw Error("对象没有闭合");
                    if (_text[_pos] == ',') { _pos++; continue; }
                    if (_text[_pos] == '}') { _pos++; return map; }
                    throw Error("对象里出现非法字符");
                }
            }

            private List<object> ParseArray()
            {
                var list = new List<object>();
                _pos++; // [
                SkipWhitespace();
                if (!AtEnd && _text[_pos] == ']')
                {
                    _pos++;
                    return list;
                }
                while (true)
                {
                    list.Add(ParseValue());
                    SkipWhitespace();
                    if (AtEnd) throw Error("数组没有闭合");
                    if (_text[_pos] == ',') { _pos++; continue; }
                    if (_text[_pos] == ']') { _pos++; return list; }
                    throw Error("数组里出现非法字符");
                }
            }

            private string ParseString()
            {
                _pos++; // "
                var sb = new StringBuilder();
                while (true)
                {
                    if (AtEnd) throw Error("字符串没有闭合");
                    char c = _text[_pos++];
                    if (c == '"') return sb.ToString();
                    if (c != '\\')
                    {
                        sb.Append(c);
                        continue;
                    }
                    if (AtEnd) throw Error("转义不完整");
                    char esc = _text[_pos++];
                    switch (esc)
                    {
                        case '"': sb.Append('"'); break;
                        case '\\': sb.Append('\\'); break;
                        case '/': sb.Append('/'); break;
                        case 'b': sb.Append('\b'); break;
                        case 'f': sb.Append('\f'); break;
                        case 'n': sb.Append('\n'); break;
                        case 'r': sb.Append('\r'); break;
                        case 't': sb.Append('\t'); break;
                        case 'u':
                            if (_pos + 4 > _text.Length) throw Error("\\u 转义不完整");
                            string hex = _text.Substring(_pos, 4);
                            if (!int.TryParse(hex, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out int code))
                            {
                                throw Error("\\u 转义不是十六进制");
                            }
                            sb.Append((char)code);
                            _pos += 4;
                            break;
                        default: throw Error("未知转义字符 \\" + esc);
                    }
                }
            }

            private object ParseNumber()
            {
                int start = _pos;
                while (_pos < _text.Length && "+-0123456789.eE".IndexOf(_text[_pos]) >= 0) _pos++;
                string token = _text.Substring(start, _pos - start);
                if (token.Length == 0) throw Error("无法识别的字符 '" + _text[start] + "'");
                if (long.TryParse(token, NumberStyles.Integer, CultureInfo.InvariantCulture, out long l)) return l;
                if (double.TryParse(token, NumberStyles.Float, CultureInfo.InvariantCulture, out double d)) return d;
                throw Error("数字格式错误：" + token);
            }

            private void Expect(string literal)
            {
                if (_pos + literal.Length > _text.Length ||
                    string.CompareOrdinal(_text, _pos, literal, 0, literal.Length) != 0)
                {
                    throw Error("期望 " + literal);
                }
                _pos += literal.Length;
            }
        }
    }

    /// <summary>解析结果取值小工具。</summary>
    internal static class Json
    {
        public static string Str(Dictionary<string, object> map, string key, string fallback = "")
        {
            if (map == null || !map.TryGetValue(key, out object v) || v == null) return fallback;
            return Convert.ToString(v, CultureInfo.InvariantCulture);
        }

        public static long Number(Dictionary<string, object> map, string key, long fallback = 0)
        {
            if (map == null || !map.TryGetValue(key, out object v) || v == null) return fallback;
            if (v is long l) return l;
            if (v is double d) return (long)d;
            string s = Convert.ToString(v, CultureInfo.InvariantCulture);
            return long.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out long parsed) ? parsed : fallback;
        }

        /// <summary>offset 既接受数字也接受 "0x2000" / "2000" 字符串。</summary>
        public static long Offset(Dictionary<string, object> map, string key)
        {
            if (map == null || !map.TryGetValue(key, out object v) || v == null) return -1;
            string s = Convert.ToString(v, CultureInfo.InvariantCulture).Trim();
            if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
            {
                return long.TryParse(s.Substring(2), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out long hex) ? hex : -1;
            }
            if (v is double d) return (long)d;
            return long.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out long dec) ? dec : -1;
        }

        public static Dictionary<string, object> Map(Dictionary<string, object> map, string key)
        {
            if (map == null || !map.TryGetValue(key, out object v)) return null;
            return v as Dictionary<string, object>;
        }

        public static List<object> List(Dictionary<string, object> map, string key)
        {
            if (map == null || !map.TryGetValue(key, out object v)) return null;
            return v as List<object>;
        }
    }
}
