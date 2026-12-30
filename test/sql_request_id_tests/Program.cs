using Microsoft.SqlServer.TransactSql.ScriptDom;

if (args.Length != 1) throw new ArgumentException("Pass the GetMachineStatusData.sql path.");
using var input = File.OpenText(args[0]);
var parser = new TSql160Parser(initialQuotedIdentifiers: true);
var script = parser.Parse(input, out var errors);
if (errors.Count != 0)
    throw new Exception(string.Join(Environment.NewLine, errors.Select(e => $"{e.Line}:{e.Column} {e.Message}")));
var contract = new ContractVisitor();
script.Accept(contract);
if (contract.OptionalIds != 1 || contract.Responses != 4 || contract.ValidationFailures != 1 || contract.HeartbeatCodes != 1)
    throw new Exception($"Unexpected contract: IDs={contract.OptionalIds}, responses={contract.Responses}, validation={contract.ValidationFailures}, HB={contract.HeartbeatCodes}");
Console.WriteLine("SQL syntax, optional NULL RequestId, all response paths, HB code and validation-failure tests passed.");

sealed class ContractVisitor : TSqlFragmentVisitor
{
    public int OptionalIds, Responses, ValidationFailures, HeartbeatCodes;
    public override void ExplicitVisit(ProcedureParameter node)
    {
        if (node.VariableName.Value != "@RequestId") return;
        if (node.Value is not NullLiteral || node.DataType is not SqlDataTypeReference type ||
            type.SqlDataTypeOption != SqlDataTypeOption.NVarChar || type.Parameters.Count != 1 ||
            type.Parameters[0].Value != "100") throw new Exception("RequestId must be optional NVARCHAR(100)=NULL.");
        ++OptionalIds;
    }
    public override void ExplicitVisit(SelectStatement node)
    {
        if (node.QueryExpression is not QuerySpecification query) { base.ExplicitVisit(node); return; }
        var columns = query.SelectElements.OfType<SelectScalarExpression>()
            .Where(c => c.ColumnName != null).ToDictionary(c => c.ColumnName.Value, c => c.Expression);
        if (!columns.ContainsKey("ErrorCode")) { base.ExplicitVisit(node); return; }
        ++Responses;
        if (columns.Count != 4 || columns["RequestId"] is not VariableReference id || id.Name != "@RequestId" ||
            columns["RequestType"] is not StringLiteral requestType || requestType.Value != "Status")
            throw new Exception("Every acknowledgement must preserve Status and echo the optional RequestId.");
        if (columns["ErrorMessage"] is StringLiteral message && message.Value == "Invalid ErrorLevel or ErrorNo.")
        {
            if (columns["ErrorCode"] is not StringLiteral code || code.Value != "01")
                throw new Exception("Rejected numeric codes cannot return success.");
            ++ValidationFailures;
        }
        base.ExplicitVisit(node);
    }
    public override void ExplicitVisit(StringLiteral node)
    {
        if (node.Value == "HB") ++HeartbeatCodes;
    }
}
