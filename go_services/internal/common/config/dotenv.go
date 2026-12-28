package config

// dotenv.go — .env 解析，规则与 C++ 侧 common/misc/env_file.* 完全一致：
//   - 忽略空行与 # 注释行，容忍 CRLF，可选 "export " 前缀
//   - KEY=VALUE，两侧去空白；VALUE 可成对单/双引号包裹
//   - 未加引号时忽略 " #" 之后的行尾注释
//   - KEY 只允许 [A-Za-z0-9_.]
// 优先级：进程环境变量 > .env（os.LookupEnv 命中即覆盖，含空值）。

import (
	"fmt"
	"os"
	"regexp"
	"strings"
)

var keyPattern = regexp.MustCompile(`^[A-Za-z0-9_.]+$`)

func parseDotEnv(text string) (map[string]string, error) {
	out := make(map[string]string)
	for i, raw := range strings.Split(strings.ReplaceAll(text, "\r\n", "\n"), "\n") {
		line := strings.TrimSpace(raw)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		if strings.HasPrefix(line, "export ") {
			line = strings.TrimSpace(strings.TrimPrefix(line, "export "))
		}
		eq := strings.IndexByte(line, '=')
		if eq < 0 {
			return nil, fmt.Errorf("第 %d 行缺少 '=': %s", i+1, line)
		}
		key := strings.TrimSpace(line[:eq])
		if !keyPattern.MatchString(key) {
			return nil, fmt.Errorf("第 %d 行 KEY 非法: %q", i+1, key)
		}
		value := strings.TrimSpace(line[eq+1:])
		if len(value) > 0 && (value[0] == '"' || value[0] == '\'') {
			// 带引号：取首个闭合引号之前的内容，引号后允许行尾注释
			end := strings.IndexByte(value[1:], value[0])
			if end < 0 {
				return nil, fmt.Errorf("第 %d 行引号未闭合: %s", i+1, key)
			}
			value = value[1 : 1+end]
		} else {
			if idx := strings.Index(value, " #"); idx >= 0 {
				value = strings.TrimSpace(value[:idx])
			}
			if strings.HasPrefix(value, "#") {
				value = ""
			}
		}
		out[key] = value // 重复 key 后写覆盖前写
	}
	return out, nil
}

func loadDotEnv(path string) (map[string]string, error) {
	if path == "" {
		return map[string]string{}, nil
	}
	data, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return map[string]string{}, nil // .env 可选；缺 key 由 ${KEY} 展开时精确报错
	}
	if err != nil {
		return nil, fmt.Errorf("无法读取 .env 文件 %s: %w", path, err)
	}
	out, err := parseDotEnv(string(data))
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return out, nil
}

// envSource 是「进程环境优先、.env 兜底」的取值源。
type envSource struct {
	file map[string]string
}

func (e envSource) Lookup(key string) (string, bool) {
	if v, ok := os.LookupEnv(key); ok {
		return v, true // 进程 env 存在即覆盖（含空值，由 Validate 判空）
	}
	if v, ok := e.file[key]; ok {
		return v, true // .env 兜底；即使为空也算已定义
	}
	return "", false
}

func (e envSource) Get(key, def string) string {
	if v, ok := e.Lookup(key); ok && strings.TrimSpace(v) != "" {
		return v
	}
	return def
}
