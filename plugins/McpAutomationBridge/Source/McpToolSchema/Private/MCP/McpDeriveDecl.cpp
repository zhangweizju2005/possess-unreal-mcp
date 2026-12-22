// McpDeriveDecl.cpp — derive a lean validation decl from an authored schema
// fragment. schema-from-decls: AppendSchema() is the single source; the
// FMcpCallDecl (transport validation) is read back out of the built JSON here,
// so the two can never drift.
#include "MCP/McpCallRegistry.h"
#include "MCP/McpSchemaBuilder.h"
#include "Dom/JsonObject.h"
#include "Misc/ScopeLock.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

static EMcpParamKind McpJsonTypeToKind(const FString& Type)
{
    if (Type == TEXT("string"))  return EMcpParamKind::String;
    if (Type == TEXT("number"))  return EMcpParamKind::Number;
    if (Type == TEXT("integer")) return EMcpParamKind::Number; // validation treats both as numeric
    if (Type == TEXT("boolean")) return EMcpParamKind::Bool;
    if (Type == TEXT("object"))  return EMcpParamKind::Object;
    if (Type == TEXT("array"))   return EMcpParamKind::Array;
    return EMcpParamKind::Any;
}

static EMcpVectorShape McpParseVectorShape(const FString& Shape)
{
    if (Shape == TEXT("vector"))   return EMcpVectorShape::Vector;
    if (Shape == TEXT("vector2d")) return EMcpVectorShape::Vector2D;
    if (Shape == TEXT("rotator"))  return EMcpVectorShape::Rotator;
    return EMcpVectorShape::None;
}

// Grow-only owning pools shared by the whole (recursive) derivation. Every Name
// pointer, member/element sub-array, and the decl itself must outlive the call —
// the returned views point straight into these and live for the process. The
// caller (McpDeriveDecl) holds a process-wide mutex across all pool writes.
using FMcpNamePool  = TArray<TUniquePtr<TArray<FString>>>;
using FMcpParamPool = TArray<TUniquePtr<TArray<FMcpParamDecl>>>;

// Constraint string storage: enum value lists, alias/default strings are
// pooled per derivation and live for the process like the names above.
struct FMcpConstraintPool
{
    TArray<TUniquePtr<TArray<FString>>> StringPools;
    TArray<TUniquePtr<TArray<const TCHAR*>>> PtrPools;
    TArray<TUniquePtr<TArray<TConstArrayView<const TCHAR*>>>> ViewPools;
};

static TConstArrayView<const TCHAR*> McpPoolStringArray(FMcpConstraintPool& Pool, const TArray<FString>& Values)
{
    if (Values.Num() == 0) { return TConstArrayView<const TCHAR*>(); }
    TArray<FString>& Strings = *Pool.StringPools.Add_GetRef(MakeUnique<TArray<FString>>());
    Strings = Values;
    TArray<const TCHAR*>& Ptrs = *Pool.PtrPools.Add_GetRef(MakeUnique<TArray<const TCHAR*>>());
    Ptrs.Reserve(Strings.Num());
    for (const FString& V : Strings) { Ptrs.Add(*V); }
    TArray<TConstArrayView<const TCHAR*>>& Views = *Pool.ViewPools.Add_GetRef(MakeUnique<TArray<TConstArrayView<const TCHAR*>>>());
    Views.Add(TConstArrayView<const TCHAR*>(Ptrs.GetData(), Ptrs.Num()));
    return Views[0];
}

static const TCHAR* McpPoolString(FMcpConstraintPool& Pool, const FString& Value)
{
    const TConstArrayView<const TCHAR*> Arr = McpPoolStringArray(Pool, {Value});
    return Arr.Num() > 0 ? Arr[0] : nullptr;
}

static void McpDeriveParamConstraints(const TSharedPtr<FJsonObject>& P,
                                      FMcpParamDecl& Decl,
                                      FMcpConstraintPool& ConstraintPools)
{
    if (!P.IsValid())
    {
        return;
    }

    // enum: closed value set (strings)
    const TArray<TSharedPtr<FJsonValue>>* EnumArr = nullptr;
    if (P->TryGetArrayField(TEXT("enum"), EnumArr) && EnumArr && EnumArr->Num() > 0)
    {
        TArray<FString> EnumValues;
        for (const TSharedPtr<FJsonValue>& V : *EnumArr)
        {
            FString S;
            if (V.IsValid() && V->TryGetString(S))
            {
                EnumValues.Add(S);
            }
        }
        if (EnumValues.Num() > 0)
        {
            Decl.EnumValues = McpPoolStringArray(ConstraintPools, EnumValues);
        }
    }

    double Number = 0.0;
    if (P->TryGetNumberField(TEXT("minimum"), Number))
    {
        Decl.bHasMinimum = true;
        Decl.Minimum = Number;
    }
    if (P->TryGetNumberField(TEXT("maximum"), Number))
    {
        Decl.bHasMaximum = true;
        Decl.Maximum = Number;
    }

    int32 IntValue = 0;
    if (P->TryGetNumberField(TEXT("maxLength"), IntValue) && IntValue > 0)
    {
        Decl.MaxLength = IntValue;
    }

    bool bNameLike = false;
    if (P->TryGetBoolField(TEXT("x-mcp-nameLike"), bNameLike))
    {
        Decl.bNameLike = bNameLike;
    }
    if (Decl.bNameLike && Decl.MaxLength <= 0)
    {
        Decl.MaxLength = 960;
    }

    FString ShapeName;
    if (P->TryGetStringField(TEXT("x-mcp-vectorShape"), ShapeName))
    {
        Decl.VectorShape = McpParseVectorShape(ShapeName);
    }

    const TArray<TSharedPtr<FJsonValue>>* RangeArr = nullptr;
    if (P->TryGetArrayField(TEXT("x-mcp-intRange"), RangeArr) && RangeArr && RangeArr->Num() == 2)
    {
        double Min = 0.0, Max = 0.0;
        if ((*RangeArr)[0]->TryGetNumber(Min) && (*RangeArr)[1]->TryGetNumber(Max))
        {
            Decl.bHasIntRange = true;
            Decl.IntRangeMin = Min;
            Decl.IntRangeMax = Max;
        }
    }

    FString Alias;
    if (P->TryGetStringField(TEXT("x-mcp-aliasOf"), Alias) && !Alias.IsEmpty())
    {
        Decl.AliasOf = McpPoolString(ConstraintPools, Alias);
    }

    if (const TSharedPtr<FJsonValue> DefaultValue = P->TryGetField(TEXT("default")))
    {
        if (DefaultValue.IsValid())
        {
            FString DefaultJson;
            switch (DefaultValue->Type)
            {
            case EJson::String:
            {
                FString Escaped = DefaultValue->AsString();
                Escaped.ReplaceInline(TEXT("\\"), TEXT("\\\\"));
                Escaped.ReplaceInline(TEXT("\""), TEXT("\\\""));
                DefaultJson = FString::Printf(TEXT("\"%s\""), *Escaped);
                break;
            }
            case EJson::Number:
                DefaultJson = FString::SanitizeFloat(DefaultValue->AsNumber());
                break;
            case EJson::Boolean:
                DefaultJson = DefaultValue->AsBool() ? TEXT("true") : TEXT("false");
                break;
            case EJson::Null:
                DefaultJson = TEXT("null");
                break;
            default:
                break;
            }
            if (!DefaultJson.IsEmpty())
            {
                Decl.DefaultJson = McpPoolString(ConstraintPools, DefaultJson);
            }
        }
    }
}

static TConstArrayView<FMcpParamDecl> McpDeriveElement(
    const TSharedPtr<FJsonObject>& ArraySchema, FMcpNamePool& NamePools, FMcpParamPool& ParamPools,
    FMcpConstraintPool& ConstraintPools);

// Derive the member schemas of one object node (its "properties", with the node's
// "required" array folded into each member's bRequired). This runs at every level,
// so a sub-schema's "required" sets bRequired on that object's members and an array
// item schema's "required" on the element's members — the transport enforces both
// on a present parent. Recurses into Object members and Array elements. Returns a
// view into a freshly pooled, never-again-grown array.
static TConstArrayView<FMcpParamDecl> McpDeriveMembers(
    const TSharedPtr<FJsonObject>& Schema, FMcpNamePool& NamePools, FMcpParamPool& ParamPools,
    FMcpConstraintPool& ConstraintPools)
{
    if (!Schema.IsValid())
    {
        return TConstArrayView<FMcpParamDecl>();
    }
    const TSharedPtr<FJsonObject> Props = Schema->GetObjectField(TEXT("properties"));
    if (!Props.IsValid())
    {
        return TConstArrayView<FMcpParamDecl>();
    }

    TSet<FString> RequiredSet;
    const TArray<TSharedPtr<FJsonValue>>* ReqArr = nullptr;
    if (Schema->TryGetArrayField(TEXT("required"), ReqArr) && ReqArr)
    {
        for (const TSharedPtr<FJsonValue>& V : *ReqArr) { RequiredSet.Add(V->AsString()); }
    }

    TArray<FString>&       Names  = *NamePools.Add_GetRef(MakeUnique<TArray<FString>>());
    TArray<FMcpParamDecl>& Params = *ParamPools.Add_GetRef(MakeUnique<TArray<FMcpParamDecl>>());

    // UE 5.8: FJsonObject::Values keys are UE::FSharedString; convert for the
    // pooled FString name storage and required-set lookups.
    Names.Reserve(Props->Values.Num());              // pass 1: stable name storage
    for (const auto& KV : Props->Values) { Names.Add(FString(*KV.Key)); }
    Params.Reserve(Names.Num());                     // pass 2: same map order → aligned
    int32 Idx = 0;
    for (const auto& KV : Props->Values)
    {
        FString Type;
        const TSharedPtr<FJsonObject> P = KV.Value->AsObject();
        if (P.IsValid())
        {
            P->TryGetStringField(TEXT("type"), Type);
        }
        const EMcpParamKind Kind = McpJsonTypeToKind(Type);

        FMcpParamDecl Decl;
        Decl.Name = *Names[Idx];
        Decl.Kind = Kind;
        Decl.bRequired = RequiredSet.Contains(FString(*KV.Key));
        McpDeriveParamConstraints(P, Decl, ConstraintPools);
        // Recurse into structured members. Each recursion appends its own pooled
        // arrays; because Params is reserved to its final size it never reallocates,
        // and the child views point into separate stable pools.
        if (Kind == EMcpParamKind::Object && P.IsValid())
        {
            Decl.Members = McpDeriveMembers(P, NamePools, ParamPools, ConstraintPools);
        }
        else if (Kind == EMcpParamKind::Array && P.IsValid())
        {
            Decl.Element = McpDeriveElement(P, NamePools, ParamPools, ConstraintPools);
        }
        Params.Add(Decl);
        ++Idx;
    }
    return Params;
}

// Derive the single element schema of an array node (its "items"). Returns a
// 0-or-1-entry view; the entry's Name is null (elements are positional).
static TConstArrayView<FMcpParamDecl> McpDeriveElement(
    const TSharedPtr<FJsonObject>& ArraySchema, FMcpNamePool& NamePools, FMcpParamPool& ParamPools,
    FMcpConstraintPool& ConstraintPools)
{
    const TSharedPtr<FJsonObject> Items =
        ArraySchema.IsValid() ? ArraySchema->GetObjectField(TEXT("items")) : nullptr;
    if (!Items.IsValid())
    {
        return TConstArrayView<FMcpParamDecl>();
    }
    FString Type;
    Items->TryGetStringField(TEXT("type"), Type);
    const EMcpParamKind Kind = McpJsonTypeToKind(Type);

    TArray<FMcpParamDecl>& Elem = *ParamPools.Add_GetRef(MakeUnique<TArray<FMcpParamDecl>>());
    Elem.Reserve(1);
    FMcpParamDecl Decl;
    Decl.Name = nullptr;
    Decl.Kind = Kind;
    McpDeriveParamConstraints(Items, Decl, ConstraintPools);
    if (Kind == EMcpParamKind::Object)
    {
        Decl.Members = McpDeriveMembers(Items, NamePools, ParamPools, ConstraintPools);
    }
    else if (Kind == EMcpParamKind::Array)
    {
        Decl.Element = McpDeriveElement(Items, NamePools, ParamPools, ConstraintPools);
    }
    Elem.Add(Decl);
    return Elem;
}

static FCriticalSection& DeriveMutex()
{
    static FCriticalSection Mutex;
    return Mutex;
}

static FMcpNamePool&                    DeriveNamePools()   { static FMcpNamePool P; return P; }
static FMcpParamPool&                   DeriveParamPools()  { static FMcpParamPool P; return P; }
static FMcpConstraintPool&              DeriveConstraintPools() { static FMcpConstraintPool P; return P; }
static TArray<TUniquePtr<FMcpCallDecl>>& DeriveDeclPool()    { static TArray<TUniquePtr<FMcpCallDecl>> P; return P; }
static TArray<TUniquePtr<TArray<FString>>>&                       DeriveGroupNamePools() { static TArray<TUniquePtr<TArray<FString>>> P; return P; }
static TArray<TUniquePtr<TArray<const TCHAR*>>>&                  DeriveGroupPtrPools()  { static TArray<TUniquePtr<TArray<const TCHAR*>>> P; return P; }
static TArray<TUniquePtr<TArray<TConstArrayView<const TCHAR*>>>>& DeriveGroupViewPools() { static TArray<TUniquePtr<TArray<TConstArrayView<const TCHAR*>>>> P; return P; }

static const FMcpCallDecl& McpDeriveFromBuiltSchema(const TCHAR* Tool, const TCHAR* Action,
                                  EMcpCallFlags Flags, const TSharedPtr<FJsonObject>& Schema,
                                  const TArray<TArray<FString>>* AuthoredGroups)
{
    FMcpNamePool& NamePools = DeriveNamePools();
    FMcpParamPool& ParamPools = DeriveParamPools();
    FMcpConstraintPool& ConstraintPools = DeriveConstraintPools();
    TArray<TUniquePtr<FMcpCallDecl>>& DeclPool = DeriveDeclPool();
    TArray<TUniquePtr<TArray<FString>>>& GroupNamePools = DeriveGroupNamePools();
    TArray<TUniquePtr<TArray<const TCHAR*>>>& GroupPtrPools = DeriveGroupPtrPools();
    TArray<TUniquePtr<TArray<TConstArrayView<const TCHAR*>>>>& GroupViewPools = DeriveGroupViewPools();

    FMcpCallDecl& Decl = *DeclPool.Add_GetRef(MakeUnique<FMcpCallDecl>());
    Decl.Tool = Tool; Decl.Action = Action; Decl.Flags = Flags;
    Decl.Params = McpDeriveMembers(Schema, NamePools, ParamPools, ConstraintPools);

    // Action annotations: derived from the authored call flags. Domain defaults
    // to the tool name; pack/core/transactional are refined by catalog metadata.
    Decl.Domain = Tool;
    Decl.Pack = nullptr;
    Decl.bCore = false;
    Decl.bMutating = EnumHasAnyFlags(Flags, EMcpCallFlags::Mutating);
    Decl.bTransactional = !EnumHasAnyFlags(Flags, EMcpCallFlags::NonTransactional);
    Decl.bReadOnly = !Decl.bMutating;
    Decl.bDestructive = EnumHasAnyFlags(Flags, EMcpCallFlags::Destructive);
    Decl.bIdempotent = false;
    Decl.bCodeExec = EnumHasAnyFlags(Flags, EMcpCallFlags::CodeExec);
    Decl.bObserves = EnumHasAnyFlags(Flags, EMcpCallFlags::Observes);

    // Required any-of groups: authored via FMcpSchemaBuilder::RequiredAnyOf(), read
    // back here — they never appear in the built JSON (published schema unchanged).
    if (AuthoredGroups && AuthoredGroups->Num() > 0)
    {
        const TArray<TArray<FString>>& GroupsRef = *AuthoredGroups;
        TArray<FString>&                       GNames = *GroupNamePools.Add_GetRef(MakeUnique<TArray<FString>>());
        TArray<const TCHAR*>&                  GPtrs  = *GroupPtrPools.Add_GetRef(MakeUnique<TArray<const TCHAR*>>());
        TArray<TConstArrayView<const TCHAR*>>& GViews = *GroupViewPools.Add_GetRef(MakeUnique<TArray<TConstArrayView<const TCHAR*>>>());

        int32 Total = 0;
        for (const TArray<FString>& G : GroupsRef) { Total += G.Num(); }
        GNames.Reserve(Total);                        // pass 1: stable member strings
        for (const TArray<FString>& G : GroupsRef)
        {
            for (const FString& Member : G) { GNames.Add(Member); }
        }
        GPtrs.Reserve(Total);                         // pass 2: TCHAR* into GNames (aligned)
        for (const FString& Member : GNames) { GPtrs.Add(*Member); }
        GViews.Reserve(GroupsRef.Num());         // pass 3: one contiguous slice per group
        int32 Off = 0;
        for (const TArray<FString>& G : GroupsRef)
        {
            GViews.Add(TConstArrayView<const TCHAR*>(GPtrs.GetData() + Off, G.Num()));
            Off += G.Num();
        }
        Decl.RequiredGroups = GViews;
    }
    return Decl;
}


const FMcpCallDecl& McpDeriveDecl(const TCHAR* Tool, const TCHAR* Action,
                                  EMcpCallFlags Flags, void (*SchemaFn)(FMcpSchemaBuilder&))
{
    FScopeLock Lock(&DeriveMutex());
    FMcpSchemaBuilder Builder;
    SchemaFn(Builder);
    const TSharedPtr<FJsonObject> Schema = Builder.Build();
    return McpDeriveFromBuiltSchema(Tool, Action, Flags, Schema, &Builder.GetRequiredGroups());
}

const FMcpCallDecl& McpDeriveDeclFromSchema(const TCHAR* Tool, const TCHAR* Action,
                                            EMcpCallFlags Flags, const TSharedPtr<FJsonObject>& Schema)
{
    FScopeLock Lock(&DeriveMutex());
    return McpDeriveFromBuiltSchema(Tool, Action, Flags, Schema, nullptr);
}
