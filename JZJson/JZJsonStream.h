#ifndef JSON_STREAM_H_
#define JSON_STREAM_H_
#include "JZStd.h"
#include "JZByteArray.h"
#include "JZOptional.h"
#include "json/json.h"

class JZFRAMEWORK_API JZJsonStream
{
public:
    JZJsonStream();
    explicit JZJsonStream(Json::Value* value);
    explicit JZJsonStream(const Json::Value* value);
    ~JZJsonStream();

    bool isError();
    void clearError();
    void setErrorString(std::string error);
    std::string errorString();

    void open(Json::Value* value);
    void open(const Json::Value* value);
    void close();

    Json::Value* curValue();
    void push(std::string name, Json::Value* value);
    void pop();

    // 路径("llm.models[0].url")是否存在。只查不写: **不改当前层, 也不置错误**
    // —— 配置里"可以整段不写"的分组用这个判断, 免得 readMemberDefault("llm.netTimeoutMs")
    //    因 llm 整段缺失而报 missing member。
    bool isExists(const std::string& name) const;
    // 路径对应的值; 不存在 / 路径不合法返回 nullptr(同样不置错误)。
    const Json::Value* findValue(const std::string& name) const;

    void operator<<(const bool& t);
    void operator>>(bool& t);

    void operator<<(const int& t);
    void operator>>(int& t);

    void operator<<(const int64_t& t);
    void operator>>(int64_t& t);

    void operator<<(const float& t);
    void operator>>(float& t);

    void operator<<(const double& t);
    void operator>>(double& t);

    void operator<<(const std::string& t);
    void operator>>(std::string& t);

    void operator<<(const JZByteArray& t);
    void operator>>(JZByteArray& t);

    template <class T>
    bool readMember(const std::string& name, T& t)
    {
        if (isError())
            return false;

        int pre_level = (int)m_values.size();
        if (!switchToMember(name))
            return false;

        *this >> t;
        popTo(pre_level);

        return !isError();
    }

    template <class T>
    bool readMemberDefault(const std::string& name, T& t, const T& default_t)
    {
        if (isError())
            return false;

        int pre_level = (int)m_values.size();
        int last_idx = str_lastIndexOf(name, ".");
        std::string child_name;
        if (last_idx == -1)
        {
            child_name = name;
        }
        else
        {
            std::string parent_name = str_mid(name, 0, last_idx);
            if (!switchToMember(parent_name))
                return false;

            child_name = str_mid(name, last_idx + 1);
        }

        Json::Value* value = curValue();
        if (value->type() != Json::objectValue)
        {
            m_errorString = "is not object";
            popTo(pre_level);
            return false;
        }

        if (!value->isMember(child_name))
        {
            t = default_t;
            popTo(pre_level);
            return true;
        }

        push(child_name, &(*value)[child_name]);
        *this >> t;
        popTo(pre_level);

        return !isError();
    }

    template <class T>
    bool readMemberOptional(const std::string& name, JZOptional<T>& t)
    {
        if (isError())
            return false;

        int pre_level = (int)m_values.size();
        int last_idx = str_lastIndexOf(name, ".");
        std::string child_name;
        if (last_idx == -1)
        {
            child_name = name;
        }
        else
        {
            std::string parent_name = str_mid(name, 0, last_idx);
            if (!switchToMember(parent_name))
                return false;

            child_name = str_mid(name, last_idx + 1);
        }

        Json::Value* value = curValue();
        if (value->type() != Json::objectValue)
        {
            m_errorString = "is not object";
            popTo(pre_level);
            return false;
        }

        if (!value->isMember(child_name))
        {
            t = JZOptional<T>::None();
            popTo(pre_level);
            return true;
        }

        push(child_name, &(*value)[child_name]);
        T tmp;
        *this >> tmp;
        if(!isError())
            t = tmp;
        popTo(pre_level);

        return !isError();
    }

    template <class T>
    bool writeMember(const std::string& name, const T& t)
    {
        Json::Value* value = curValue();
        if (value->type() == Json::nullValue)
            *value = Json::objectValue;
        if (value->type() != Json::objectValue)
        {
            m_errorString = "is not object";
            return false;
        }

        if (value->isMember(name))
        {
            m_errorString = name + " is exist";
            return false;
        }

        push(name, &(*value)[name]);
        *this << t;
        pop();
        return true;
    }

    // 写入可选成员：有值则写入值，无值（JZOptional::None）则写入 null。
    // 注意：传入的是 JZOptional<T> 本身（而非 .value()），否则 None 时 .value() 会断言失败。
    template <class T>
    bool writeMemberOptional(const std::string& name, const JZOptional<T>& t)
    {
        Json::Value* value = curValue();
        if (value->type() == Json::nullValue)
            *value = Json::objectValue;
        if (value->type() != Json::objectValue)
        {
            m_errorString = "is not object";
            return false;
        }

        if (value->isMember(name))
        {
            m_errorString = name + " is exist";
            return false;
        }

        if (t.isNone())
        {
            (*value)[name] = Json::nullValue;
            return true;
        }

        push(name, &(*value)[name]);
        *this << t.value();
        pop();
        return true;
    }

protected:
    struct JsonPath
    {
        std::string name;
        Json::Value* value;
    };

    bool switchToMember(const std::string& name);
    void popTo(int level);

    void makeError(std::string str);
    std::string m_errorString;
    std::vector<JsonPath> m_values;
};

template <class T>
void operator<<(JZJsonStream& s, const std::vector<T>& list)
{
    Json::Value* value = s.curValue();
    Json::Value array(Json::arrayValue);
    for (int i = 0; i < (int)list.size(); i++)
    {
        Json::Value v;
        s.push("[" + std::to_string(i) + "]", &v);
        s << list[i];
        s.pop();

        array.append(v);
    }

    *value = array;
}

template <class T>
void operator>>(JZJsonStream& s, std::vector<T>& list)
{
    Json::Value* value = s.curValue();
    if (value->type() != Json::arrayValue)
    {
        s.setErrorString("value is not array");
        return;
    }

    for (int i = 0; i < (int)value->size(); i++)
    {
        T t;

        s.push("[" + std::to_string(i) + "]", &(*value)[i]);
        s >> t;
        s.pop();

        list.push_back(t);
    }
}

template <class T>
void operator<<(JZJsonStream& s, const std::map<std::string, T>& mapData)
{
    Json::Value* value = s.curValue();
    Json::Value obj(Json::objectValue);

    for (const auto& pair : mapData)
    {
        const std::string& key = pair.first;
        const T& data = pair.second;

        Json::Value v;
        s.push(key, &v);
        s << data;
        s.pop();

        obj[key] = v;
    }

    *value = obj;
}

template <class T>
void operator>>(JZJsonStream& s, std::map<std::string, T>& mapData)
{
    Json::Value* value = s.curValue();
    if (value->type() != Json::objectValue)
    {
        s.setErrorString("value is not object");
        return;
    }

    mapData.clear();
    const Json::Value::Members& keys = value->getMemberNames();
    for (const std::string& key : keys)
    {
        T t;
        s.push(key, &(*value)[key]);
        s >> t;
        s.pop();

        mapData.emplace(key, std::move(t));
    }
}

class JZFRAMEWORK_API JZJsonHelper
{
public:
    template <class T>
    static bool loadFromJson(T& t, const Json::Value& obj, std::string& error_message)
    {
        JZJsonStream s;
        s.open((Json::Value*)&obj);
        s >> t;
        if (s.isError())
        {
            error_message = s.errorString();
            return false;
        }
        return true;
    }

    template <class T>
    static void saveToJson(const T& t, Json::Value& obj)
    {
        JZJsonStream s;
        s.open(&obj);
        s << t;
    }

    static bool isRpcSuccess(const Json::Value& obj, std::string& error);
};

#endif  // !JSON_STREAM_H_
